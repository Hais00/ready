// SPDX-License-Identifier: GPL-3.0-only
// Metal compatibility subset for the ARM64 hosted-game session. All shader
// execution, clears, draws and copies belong to the Ready Vulkan renderer.
#import "ReadyNativeMetal.h"
#import "ReadyNativeDirty.h"
#import "ReadyHostedGameProtocol.h"
#import "ReadyNativeTransport.h"
#import "ReadyNativeTrack.h"
#define RNP_COMPONENT "metal"
#import "ReadyNativeProfile.h"
#import "ReadyNativePlacement.h"
#import <Foundation/Foundation.h>
#import <math.h>
#import <objc/runtime.h>
#import <stdatomic.h>

static NSString *const RNVErrorDomain = @"app.ready.native-metal";
static NSError *RNVError(NSString *reason) {
    if (!reason) {
        const char *why = RNMError();
        if (why && *why) reason = [NSString stringWithUTF8String:why];
    }
    return [NSError
        errorWithDomain:RNVErrorDomain
                   code:1
               userInfo:@{NSLocalizedDescriptionKey : reason ?: @"Ready external renderer rejected the operation"}];
}
static id RNVFailAt(NSError **error, NSString *reason, const char *api) {
    NSError *value = RNVError(reason);
    if (error) {
        *error = value;
        // A caller can discard its NSError. Report the first failing API
        // only, without arguments or renderer/compiler diagnostic text.
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            fprintf(stderr, "Ready Metal: first API error at %s (%s)\n", api, reason ? "frontend" : "renderer");
        });
    } else if (reason) {
        NSLog(@"Ready Metal: %@", reason);
    } else {
        NSLog(@"Ready Metal: renderer rejected %s", api);
    }
    return nil;
}
#define RNVFail(error, reason) RNVFailAt((error), (reason), __func__)
static uint32_t RNVFloat(double value) {
    float number = (float)value;
    uint32_t result;
    memcpy(&result, &number, sizeof(result));
    return result;
}
static BOOL RNVWithin(NSUInteger offset, NSUInteger length, NSUInteger capacity) {
    return offset <= capacity && length <= capacity - offset;
}
// The original wire format has a 4-byte texel and a single 2D image.
static BOOL RNVLegacyTextureFormat(MTLPixelFormat f) {
    return f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatBGRA8Unorm_sRGB || f == MTLPixelFormatRGBA8Unorm ||
           f == MTLPixelFormatRGBA8Unorm_sRGB || f == MTLPixelFormatR32Float || f == MTLPixelFormatDepth32Float;
}
static BOOL RNVColor(MTLPixelFormat f) {
    // All formats in this set have a checked texel layout in both endpoints.
    switch ((uint32_t)f) {
    case 1:
    case 10 ... 14: case 20: case 22 ... 25: case 30 ... 34:
    case 53 ... 55: case 60: case 62 ... 65: case 70 ... 74: case 80: case 81:
    case 90 ... 94: case 103 ... 105: case 110: case 112 ... 115: case 123 ... 125:
        return YES;
    default: return NO;
    }
}
static BOOL RNVIsAspectFormat(MTLPixelFormat f) {
    return f==MTLPixelFormatDepth16Unorm || f==MTLPixelFormatDepth32Float ||
        f==MTLPixelFormatStencil8 || f==MTLPixelFormatDepth32Float_Stencil8 || f==MTLPixelFormatX32_Stencil8;
}
static BOOL RNVBlockCompressed(MTLPixelFormat f) {
    return (f >= MTLPixelFormatBC1_RGBA && f <= MTLPixelFormatBC3_RGBA_sRGB) ||
           (f >= MTLPixelFormatBC4_RUnorm && f <= MTLPixelFormatBC5_RGSnorm) ||
           (f >= MTLPixelFormatBC6H_RGBFloat && f <= MTLPixelFormatBC7_RGBAUnorm_sRGB);
}
static BOOL RNVIdentitySwizzle(MTLTextureSwizzleChannels c) {
    return c.red == MTLTextureSwizzleRed && c.green == MTLTextureSwizzleGreen && c.blue == MTLTextureSwizzleBlue &&
           c.alpha == MTLTextureSwizzleAlpha;
}
static NSUInteger RNVMipSize(NSUInteger base, NSUInteger level) { return MAX((NSUInteger)1, base >> level); }
// Metal lazily instantiates the default descriptors even for depth-only
// state. Keep the compact command when both faces use those defaults.
static BOOL RNVNoStencil(MTLStencilDescriptor *s) {
    return !s || (s.stencilCompareFunction == MTLCompareFunctionAlways &&
                  s.stencilFailureOperation == MTLStencilOperationKeep &&
                  s.depthFailureOperation == MTLStencilOperationKeep &&
                  s.depthStencilPassOperation == MTLStencilOperationKeep &&
                  s.readMask == UINT32_MAX && s.writeMask == UINT32_MAX);
}
// What the frontend itself costs a thread, apart from what it waits for.
static uint64_t RNVThreadTime(void) { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }
static dispatch_queue_t RNVSubmissionQueue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create(
            "app.ready.native-metal.submit",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    });
    return queue;
}

// Deliberately partial Metal protocols. Unimplemented operations must fail;
// they are never forwarded to an Apple Metal object.
// Asynchronous sessions. CPU-visible buffers that are not the renderer's own
// memory and whose address left the process: only those need a readback after
// a store to an address that no binding names.
static _Atomic NSUInteger RNVAddressedBuffers;
// Live buffers of the staged path: CPU storage that is not the renderer's own
// memory. Without one, no submission has anything to scan, upload or delay.
static _Atomic NSUInteger RNVStagedBuffers;

// Object addresses to one word. It holds no reference and is only compared, so
// whoever fills it must keep the objects alive for as long as it is consulted.
typedef struct { const void *key; uint64_t value; } RNVMapSlot;
typedef struct { RNVMapSlot *slots; NSUInteger count, mask; } RNVMap;
static inline NSUInteger RNVMapHome(const void *key, NSUInteger mask) {
    return (NSUInteger)((((uintptr_t)key >> 4) * UINT64_C(0x9e3779b97f4a7c15)) >> 32) & mask;
}
static inline RNVMapSlot *RNVMapFind(const RNVMap *map, const void *key) {
    if (!map->slots) return NULL;
    for (NSUInteger i = RNVMapHome(key, map->mask);; i = (i + 1) & map->mask) {
        if (map->slots[i].key == key) return &map->slots[i];
        if (!map->slots[i].key) return NULL;
    }
}
static void RNVMapSet(RNVMap *map, const void *key, uint64_t value) {
    RNVMapSlot *found = RNVMapFind(map, key);
    if (found) {
        found->value = value;
        return;
    }
    // At most half full, so that a search always ends.
    if (!map->slots || (map->count + 1) * 2 > map->mask + 1) {
        const NSUInteger capacity = map->slots ? (map->mask + 1) * 2 : 64;
        RNVMapSlot *slots = calloc(capacity, sizeof *slots);
        if (!slots) [NSException raise:NSMallocException format:@"Ready Metal cannot track resources"];
        for (NSUInteger j = 0; map->slots && j <= map->mask; ++j) {
            if (!map->slots[j].key) continue;
            NSUInteger i = RNVMapHome(map->slots[j].key, capacity - 1);
            while (slots[i].key) i = (i + 1) & (capacity - 1);
            slots[i] = map->slots[j];
        }
        free(map->slots);
        map->slots = slots;
        map->mask = capacity - 1;
    }
    NSUInteger i = RNVMapHome(key, map->mask);
    while (map->slots[i].key) i = (i + 1) & map->mask;
    map->slots[i] = (RNVMapSlot){key, value};
    map->count++;
}
static void RNVMapClear(RNVMap *map) {
    free(map->slots);
    *map = (RNVMap){0};
}

// Records and inline data as they are encoded. Sealing hands the allocation to
// the submission path without a copy. Once the renderer has read it, it waits here
// for the next command buffer: a frame's streams keep their size, and fresh pages
// would have to be cleared by the kernel and filled by doubling every time.
typedef struct { uint8_t *bytes; size_t length, capacity; } RNVStreamBytes;
enum { RNVStreamCount = 64, RNVStreamHeld = 64u << 20, RNVStreamFirst = 4096 };
static struct {
    pthread_mutex_t lock;
    size_t count, held;
    struct { uint8_t *bytes; size_t capacity; } streams[RNVStreamCount];
} RNVStreams = {.lock = PTHREAD_MUTEX_INITIALIZER};
static void RNVRecycle(uint8_t *bytes, size_t capacity) {
    pthread_mutex_lock(&RNVStreams.lock);
    const BOOL keep = RNVStreams.count < RNVStreamCount && capacity <= RNVStreamHeld - RNVStreams.held;
    if (keep) {
        RNVStreams.streams[RNVStreams.count].bytes = bytes;
        RNVStreams.streams[RNVStreams.count++].capacity = capacity;
        RNVStreams.held += capacity;
    }
    pthread_mutex_unlock(&RNVStreams.lock);
    if (!keep) free(bytes);
}
// The newest first: its pages are the likeliest to be in a cache. NULL for none.
static BOOL RNVReuse(RNVStreamBytes *stream, size_t needed) {
    BOOL found = NO;
    pthread_mutex_lock(&RNVStreams.lock);
    for (size_t i = RNVStreams.count; i-- && !found;) {
        if (RNVStreams.streams[i].capacity < needed) continue;
        *stream = (RNVStreamBytes){RNVStreams.streams[i].bytes, 0, RNVStreams.streams[i].capacity};
        RNVStreams.held -= stream->capacity;
        RNVStreams.streams[i] = RNVStreams.streams[--RNVStreams.count];
        found = YES;
    }
    pthread_mutex_unlock(&RNVStreams.lock);
    return found;
}
static void RNVGrow(RNVStreamBytes *stream, size_t more) {
    if (!stream->capacity && RNVReuse(stream, more)) return;
    size_t capacity = stream->capacity ?: RNVStreamFirst;
    while (capacity - stream->length < more) capacity *= 2;
    uint8_t *bytes = realloc(stream->bytes, capacity);
    if (!bytes) [NSException raise:NSMallocException format:@"Ready Metal cannot record commands"];
    stream->bytes = bytes;
    stream->capacity = capacity;
}
static inline void *RNVExtend(RNVStreamBytes *stream, size_t n) {
    if (__builtin_expect(n > stream->capacity - stream->length, 0)) RNVGrow(stream, n);
    void *end = stream->bytes + stream->length;
    stream->length += n;
    return end;
}
static NSData *RNVSeal(RNVStreamBytes *stream) {
    const size_t capacity = stream->capacity;
    NSData *data = NSData.data;
    if (stream->length)
        data = [[NSData alloc] initWithBytesNoCopy:stream->bytes
                                            length:stream->length
                                       deallocator:^(void *bytes, NSUInteger length) {
                                           RNVRecycle(bytes, capacity);
                                       }];
    else if (capacity)
        RNVRecycle(stream->bytes, capacity);
    *stream = (RNVStreamBytes){0};
    return data;
}
// A sealed stream as the renderer borrows it: one more reference until it is read.
static void RNVReturn(void *owner) { CFRelease(owner); }
static RNMLocalPiece RNVLend(NSData *data) {
    return data.length ? (RNMLocalPiece){data.bytes, data.length, RNVReturn, (void *)CFBridgingRetain(data)}
                       : (RNMLocalPiece){NULL, 0, RNVReturn, (void *)CFBridgingRetain(NSData.data)};
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-property-implementation"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

// ID/address bytes copied into an argument table have no Objective-C
// references. The service can only protect them once RNMSubmit reaches it.
// An epoch is a command buffer from its first heap declaration, or else its
// commit, until it completes or is dropped. A released handle stays while an
// epoch opened before the release can still reach it: one not yet committed,
// or committed after the first export. Later epochs never extend it.
typedef struct {
    uint64_t handle, first, until;
    uint64_t twin; // the block that tracks a twinned heap member, or zero
    size_t offset;
} RNVExport;
@interface RNVCommitEpoch : NSObject
@property(nonatomic) uint64_t opened, serial; // serial zero until commit
@property(nonatomic,strong) NSMutableData *pending;
@end
@implementation RNVCommitEpoch
@end

// No transport calls, heap locks or resource references under this lock.
// The array holds the outstanding epochs in opening order, even when another
// queue progresses past a command parked on an event. The newest number given
// and the oldest one outstanding are read without the lock.
static uint64_t RNVCommitSerial;
static _Atomic uint64_t RNVOpened, RNVOldestOpen = UINT64_MAX;
static NSMutableArray<RNVCommitEpoch *> *RNVCommits;
static uint64_t RNVFirstExport(void) {
    @synchronized(RNVCommitEpoch.class) {
        return RNVCommitSerial + 1;
    }
}
static RNVCommitEpoch *RNVEpoch(RNVCommitEpoch *epoch, BOOL commit) {
    const BOOL opening = !epoch;
    if (opening) epoch = [RNVCommitEpoch new];
    @synchronized(RNVCommitEpoch.class) {
        if (opening) {
            if (!RNVCommits) RNVCommits = [NSMutableArray new];
            epoch.opened = atomic_fetch_add(&RNVOpened, 1) + 1;
            [RNVCommits addObject:epoch];
            atomic_store(&RNVOldestOpen, RNVCommits.firstObject.opened);
        }
        if (commit) epoch.serial = ++RNVCommitSerial;
    }
    return epoch;
}
// Gives the ticket to the newest of the first `count` epochs that needs it.
static BOOL RNVHoldExport(NSUInteger count, RNVExport ticket) {
    while (count) {
        RNVCommitEpoch *epoch = RNVCommits[--count];
        if (epoch.opened > ticket.until || (epoch.serial && epoch.serial < ticket.first)) continue;
        if (!epoch.pending) epoch.pending = [NSMutableData data];
        [epoch.pending appendBytes:&ticket length:sizeof(ticket)];
        return YES;
    }
    return NO;
}
static void RNVTwinForget(uint64_t share, uint64_t handle, size_t offset);
static void RNVDropHandle(RNVExport ticket) {
    if (ticket.twin) RNVTwinForget(ticket.twin, ticket.handle, ticket.offset);
    RNMRelease(ticket.handle);
}
// A zero `until` is now.
static void RNVReleaseHandle(RNVExport ticket) {
    if (!ticket.handle) return;
    if (ticket.first) {
        @synchronized(RNVCommitEpoch.class) {
            if (!ticket.until) ticket.until = atomic_load(&RNVOpened);
            if (RNVHoldExport(RNVCommits.count, ticket)) return;
        }
    }
    RNVDropHandle(ticket);
}
static void RNVEndEpoch(RNVCommitEpoch *epoch) {
    if (!epoch) return;
    @synchronized(RNVCommitEpoch.class) {
        const NSUInteger index = [RNVCommits indexOfObjectIdenticalTo:epoch];
        [RNVCommits removeObjectAtIndex:index];
        atomic_store(&RNVOldestOpen, RNVCommits.count ? RNVCommits.firstObject.opened : UINT64_MAX);
        // An older wait on another queue can still name these handles.
        RNVExport *tickets = epoch.pending.mutableBytes;
        for (NSUInteger i = 0; i < epoch.pending.length / sizeof(*tickets); ++i)
            if (RNVHoldExport(index, tickets[i])) tickets[i].handle = 0;
    }
    const RNVExport *tickets = epoch.pending.bytes;
    for (NSUInteger i = 0; i < epoch.pending.length / sizeof(*tickets); ++i)
        if (tickets[i].handle) RNVDropHandle(tickets[i]);
}

@interface RNVObject : NSObject {
@package
    _Atomic uint64_t _handle;
}
@property uint64_t firstExport;
@property(copy) NSString *label;
@property(nonatomic) uint64_t handle;
@property(readonly) id<MTLDevice> device;
@end
@implementation RNVObject
- (uint64_t)handle {
    return atomic_load_explicit(&_handle, memory_order_relaxed);
}
- (void)setHandle:(uint64_t)handle {
    atomic_store_explicit(&_handle, handle, memory_order_relaxed);
}
- (id<MTLDevice>)device {
    return RNMHostedDevice();
}
- (void)dealloc {
    RNVReleaseHandle((RNVExport){.handle = self.handle, .first = _firstExport});
}
- (void)doesNotRecognizeSelector:(SEL)selector {
    NSLog(@"Ready external Metal: unsupported %@.%@", NSStringFromClass(self.class), NSStringFromSelector(selector));
    [super doesNotRecognizeSelector:selector];
}
@end

// Shader-visible values are not protocol object handles. Resolve them
// lazily on the admitted session and cache only for this object's lifetime.
// A resource ID is index | (translator word << 32). Index zero denotes nil.
static uint64_t RNVShaderValue(RNVObject *object, _Atomic uint64_t *cached, BOOL buffer) {
    if (!RNMConnected() || !object.handle) return 0;
    uint64_t known = atomic_load_explicit(cached, memory_order_acquire);
    if (known) return known;
    @synchronized(object) {
        known = atomic_load_explicit(cached, memory_order_relaxed);
        if (!known) {
            uint64_t value = buffer ? RNMBufferGPUAddress(object.handle) : RNMResourceID(object.handle);
            if (buffer ? value != 0 : (uint32_t)value != 0) {
                object.firstExport = RNVFirstExport();
                atomic_store_explicit(cached, value, memory_order_release);
                known = value;
            }
        }
        return known;
    }
}
static MTLResourceID RNVResourceID(RNVObject *object, _Atomic uint64_t *cached) {
    _Static_assert(sizeof(MTLResourceID) == sizeof(uint64_t), "Unexpected Metal resource ID size");
    uint64_t value = RNVShaderValue(object, cached, NO);
    MTLResourceID result;
    memcpy(&result, &value, sizeof result);
    return result;
}

// A detached, immutable array per setter transaction. The function can
// outlive later setter calls, reset, copies, and the original values object.
static char RNVConstantKey;
enum { RNVConstantLimit = 64 };
static size_t RNVScalarWidth(MTLDataType type) {
    switch (type) {
    case MTLDataTypeBool:
    case MTLDataTypeChar:
    case MTLDataTypeUChar:
        return 1;
    case MTLDataTypeHalf:
    case MTLDataTypeShort:
    case MTLDataTypeUShort:
        return 2;
    case MTLDataTypeFloat:
    case MTLDataTypeInt:
    case MTLDataTypeUInt:
        return 4;
    default:
        return 0;
    }
}
static void RNVSetSnapshot(MTLFunctionConstantValues *values, id snapshot) {
    objc_setAssociatedObject(values, &RNVConstantKey, snapshot, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static id RNVSnapshot(MTLFunctionConstantValues *values) {
    if (!values) return nil;
    @synchronized(values) {
        return objc_getAssociatedObject(values, &RNVConstantKey);
    }
}
void RNMRecordConstants(MTLFunctionConstantValues *values, const void *bytes, MTLDataType type, NSRange indices) {
    if (!values || !RNMConnected()) return;
    @synchronized(values) {
        id saved = RNVSnapshot(values);
        if (saved == NSNull.null) return;
        size_t width = RNVScalarWidth(type);
        if (!width || !bytes || indices.length > RNVConstantLimit ||
            !RNVWithin(indices.location, indices.length, (NSUInteger)UINT16_MAX + 1)) {
            RNVSetSnapshot(values, NSNull.null);
            return;
        }
        NSData *previous = saved;
        RNMFunctionConstant table[RNVConstantLimit];
        NSUInteger count = previous.length / sizeof(*table);
        if (count) memcpy(table, previous.bytes, previous.length);
        for (NSUInteger i = 0; i < indices.length; i++) {
            RNMFunctionConstant record = {.index = (uint32_t)(indices.location + i), .type = (uint32_t)type};
            memcpy(&record.bits, (const uint8_t *)bytes + width * i, width);
            if (type == MTLDataTypeBool && record.bits > 1) {
                RNVSetSnapshot(values, NSNull.null);
                return;
            }
            NSUInteger slot = 0;
            while (slot < count && table[slot].index < record.index)
                slot++;
            if (slot == count || table[slot].index != record.index) {
                if (count >= RNVConstantLimit) {
                    RNVSetSnapshot(values, NSNull.null);
                    return;
                }
                if (slot < count) memmove(table + slot + 1, table + slot, (count - slot) * sizeof(*table));
                count++;
            }
            table[slot] = record;
        }
        RNVSetSnapshot(values, [NSData dataWithBytes:table length:count * sizeof(*table)]);
    }
}
void RNMRejectNamedConstants(MTLFunctionConstantValues *values) {
    if (!values || !RNMConnected()) return;
    @synchronized(values) {
        RNVSetSnapshot(values, NSNull.null);
    }
}
void RNMResetConstants(MTLFunctionConstantValues *values) {
    if (!values || !RNMConnected()) return;
    @synchronized(values) {
        RNVSetSnapshot(values, NSData.data);
    }
}
void RNMCopyConstants(MTLFunctionConstantValues *source, MTLFunctionConstantValues *destination) {
    if (!source || !destination || source == destination || !RNMConnected()) return;
    id snapshot = RNVSnapshot(source);
    @synchronized(destination) {
        RNVSetSnapshot(destination, snapshot);
    }
}

@interface RNVLibrary : RNVObject <MTLLibrary>
@property(strong) NSDictionary<NSString *, NSNumber *> *functions;
@end
@interface RNVFunction : RNVObject <MTLFunction>
@property(strong) RNVLibrary *library;
@property(strong) NSString *name;
@property MTLFunctionType functionType;
@property(readonly) uint64_t sourceHandle;
@end
@implementation RNVFunction
- (uint64_t)sourceHandle {
    // A specialized handle is bound by the renderer to this library and name.
    // RNVObject releases it only once all retaining pipelines are gone.
    return self.handle ?: self.library.handle;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index {
    return nil;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index
                                                 reflection:(MTLAutoreleasedArgument *)out {
    if (out) *out = nil;
    return nil;
}
- (NSDictionary *)functionConstantsDictionary {
    return @{};
}
- (MTLPatchType)patchType {
    return MTLPatchTypeNone;
}
- (NSInteger)patchControlPointCount {
    return -1;
}
- (NSArray *)vertexAttributes {
    return nil;
}
- (NSArray *)stageInputAttributes {
    return nil;
}
- (MTLFunctionOptions)options {
    return MTLFunctionOptionNone;
}
@end
static void RNVRecordFunction(void *context, const char *name, uint32_t kind) {
    NSMutableDictionary *functions = (__bridge NSMutableDictionary *)context;
    NSString *key = name ? [NSString stringWithUTF8String:name] : nil;
    if (key.length) functions[key] = @(kind);
}
@implementation RNVLibrary
- (NSString *)installName {
    return nil;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name snapshot:(id)snapshot error:(NSError **)error {
    if (!name.length) return RNVFail(error, @"Missing Metal function name");
    if (snapshot == NSNull.null)
        return RNVFail(error, @"Ready Metal requires up to 64 scalar function constants specified by index");
    RNVFunction *function = (id)[self newFunctionWithName:name];
    if (!function) return RNVFail(error, @"Metal function not found");
    if (snapshot) {
        NSData *records = snapshot;
        uint32_t count = (uint32_t)(records.length / sizeof(RNMFunctionConstant));
        function.handle = RNMCreateSpecializedFunction(self.handle, function.name.UTF8String, records.bytes, count);
        if (!function.handle) return RNVFail(error, nil);
    }
    return function;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)values
                                 error:(NSError **)error {
    id snapshot = values ? (RNVSnapshot(values) ?: NSNull.null) : nil;
    return [self newFunctionWithName:name snapshot:snapshot error:error];
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d error:(NSError **)error {
    if (d.specializedName.length || d.options || d.binaryArchives.count)
        return RNVFail(error, @"Unsupported Ready Metal function options");
    return [self newFunctionWithName:d.name constantValues:d.constantValues error:error];
}
- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)values
          completionHandler:(void (^)(id<MTLFunction>, NSError *))completion {
    NSString *symbol = [name copy];
    id snapshot = values ? (RNVSnapshot(values) ?: NSNull.null) : nil;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLFunction> function = [self newFunctionWithName:symbol snapshot:snapshot error:&error];
        completion(function, error);
    });
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction>, NSError *))completion {
    if (descriptor.specializedName.length || descriptor.options || descriptor.binaryArchives.count) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            completion(nil, RNVError(@"Unsupported Ready Metal function options"));
        });
        return;
    }
    [self newFunctionWithName:descriptor.name constantValues:descriptor.constantValues completionHandler:completion];
}
- (NSArray *)functionNames {
    return self.functions.allKeys;
}
- (MTLLibraryType)type {
    return MTLLibraryTypeExecutable;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name {
    NSNumber *type = self.functions[name];
    if (!type) return nil;
    RNVFunction *function = [RNVFunction new];
    function.library = self;
    function.name = [name copy];
    function.functionType = type.unsignedIntegerValue;
    return function;
}
@end

// Track live buffer and texture payload sizes only. The service owns
// allocation alignment, staging and driver-private bookkeeping.
static _Atomic NSUInteger RNVResourceBytes;
// The renderer's further blocks of a private automatic heap: an offset from
// 1 << 48 up says which one holds it and how long that block is.
static const uint64_t RNVHeapExtension = 1ULL << 48;
static NSRange RNVExtensionBlock(uint64_t offset) {
    return NSMakeRange(offset >> 32 << 32, ((offset >> 32) & 0xffff) << 16);
}
@class RNVResource, RNVHeapBuffers;
typedef struct { NSUInteger offset, size; uint64_t until; } RNVHeapRange;
@interface RNVHeap : RNVObject <MTLHeap> {
    NSHashTable<RNVResource *> *_members, *_aliases;
    // The buffers without shared memory. Only those are pinned by a declaration.
    NSHashTable<RNVResource *> *_staged;
    __weak RNVHeapBuffers *_stagedSnapshot;
    // Bytes of released members whose release still waits for GPU work.
    NSMutableData *_released;
    NSUInteger _size, _span, _releasedLimit;
    // The further blocks seen in placements. Nil where the heap cannot grow.
    NSMutableIndexSet *_extensions;
@package
    // One creation at a time, placement decisions included. Recording threads
    // never take it: the heap's own lock is never held over a renderer's answer.
    NSLock *_creating;
    _Atomic NSUInteger _generation; // staged membership, written with the heap locked
    _Atomic uint64_t _cpuMappingGeneration;
    _Atomic uint64_t _declaredAt;   // the newest epoch that declared this heap
    // Aliasable reservations the renderer has not been told to take back. The
    // weak tables lose an object when its deallocation begins, this count only
    // once its release is on its way.
    _Atomic NSUInteger _aliasesHeld;
}
@property(readonly) MTLResourceOptions resourceOptions;
@property(readonly) MTLHeapType type;
- (instancetype)initWithDescriptor:(MTLHeapDescriptor *)descriptor;
- (NSUInteger)pinStagedIn:(NSMutableSet<RNVObject *> *)resources after:(NSUInteger)generation;
- (void)registerAlias:(RNVResource *)resource;
- (void)forgetAlias:(RNVResource *)resource;
- (void)retireBuffer:(RNVResource *)resource;
- (void)keepRange:(RNVHeapRange)range;
@end

// Of the heap of an aliasable resource: its reservation is out, or on its way back.
static void RNVAliasHeld(RNVHeap *heap);
static void RNVAliasGone(RNVHeap *heap);

@interface RNVResource : RNVObject {
    NSUInteger _payloadBytes;
@package
    // Pins of explicit bindings and of declared staged members.
    _Atomic NSUInteger _pins;
    _Atomic bool _aliasable; // set once, with the heap locked
    uint64_t _retiredAt;     // the newest epoch at that moment
    BOOL _returning;         // the renderer is taking the reservation back; heap locked
    RNVHeap *_ownerHeap;
}
@property(nonatomic,strong) RNVHeap *ownerHeap;
@property NSUInteger placementOffset, heapAllocation;
@property BOOL reservationReturned;
- (BOOL)pinIn:(NSMutableSet<RNVObject *> *)resources;
- (void)unpin;
- (BOOL)holdsAlias;
- (void)releaseHandle;
- (void)discardRetired;
- (void)trackAllocation;
@property MTLResourceOptions resourceOptions;
@property(readonly) MTLStorageMode storageMode;
@property(readonly) NSUInteger allocatedSize;
@end
@implementation RNVResource
- (void)trackAllocation {
    _payloadBytes = self.allocatedSize;
    atomic_fetch_add_explicit(&RNVResourceBytes, _payloadBytes, memory_order_relaxed);
}
- (void)dealloc {
    // The renderer's object can outlive this one, while earlier commands may
    // still read its exported ID. Where the renderer can return the heap bytes
    // they are free from now on, as in Metal, and whatever takes them is used
    // by later GPU work only. Elsewhere they are taken until the release.
    if (_ownerHeap && self.firstExport && self.handle && !_reservationReturned) {
        if (self.canReturnReservation) RNMHeapReturn(_ownerHeap.handle, self.handle);
        else [_ownerHeap keepRange:(RNVHeapRange){_placementOffset, _heapAllocation,
                                                  self.lastDeclaration ?: atomic_load(&RNVOpened)}];
    }
    [self releaseHandle];
    atomic_fetch_sub_explicit(&RNVResourceBytes, _payloadBytes, memory_order_relaxed);
}
// Its heap counts it among the aliasable reservations not given back.
- (BOOL)holdsAlias {
    return self.handle && atomic_load(&_aliasable) && !_reservationReturned;
}
- (void)releaseHandle {
    const uint64_t old = self.handle;
    const BOOL held = self.holdsAlias;
    self.handle = 0;
    RNVReleaseHandle((RNVExport){.handle = old, .first = self.firstExport, .until = self.lastDeclaration});
    if (held) RNVAliasGone(_ownerHeap);
}
// The newest epoch whose declaration can still reach the object, or zero for
// all up to now. An aliasable texture is still bound and its ID still read, so
// declarations made after it became aliasable count too.
- (uint64_t)lastDeclaration {
    return self.deferAliasRelease ? 0 : _retiredAt;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    // Ready keeps live resources resident and never discards their contents.
    return MTLPurgeableStateNonVolatile;
}
- (MTLStorageMode)storageMode {
    return (_resourceOptions & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
}
- (MTLCPUCacheMode)cpuCacheMode {
    return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift;
}
- (MTLHazardTrackingMode)hazardTrackingMode {
    if (!_ownerHeap) return MTLHazardTrackingModeTracked;
    MTLHazardTrackingMode mode =
        (_resourceOptions & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift;
    return mode == MTLHazardTrackingModeDefault ? _ownerHeap.hazardTrackingMode : mode;
}
- (id<MTLHeap>)heap {
    return _ownerHeap;
}
- (NSUInteger)heapOffset {
    return _ownerHeap.type == MTLHeapTypePlacement ? _placementOffset : 0;
}
// A texture can become aliasable before the frame graph creates its
// views. Its reservation stays live until an allocation actually needs it.
// View creation and reuse serialize on the same heap, not globally.
- (BOOL)deferAliasRelease { return NO; }
- (BOOL)canAliasImage { return NO; }
// The renderer can take this reservation back while the object lives.
- (BOOL)canReturnReservation { return NO; }
// Work that declared the heap before the retirement may still reach the member
// through an exported address or ID. An image of the common pool returns its
// reservation whatever was declared.
- (BOOL)declared {
    return !self.canAliasImage && self.firstExport && atomic_load(&RNVOldestOpen) <=
        MIN(self.lastDeclaration ?: atomic_load(&RNVOpened), atomic_load(&_ownerHeap->_declaredAt));
}
// Without the lock the pin comes first and the flag is read after, both
// sequentially consistent: a pin that stands is seen by whoever retires.
- (BOOL)pinIn:(NSMutableSet<RNVObject *> *)resources {
    if (!resources) return NO;
    const BOOL held = [resources containsObject:self];
    if (!held) atomic_fetch_add(&_pins, 1);
    if (!atomic_load(&_aliasable) && self.handle) {
        if (!held) [resources addObject:self];
        return YES;
    }
    if (!held) [self unpin];
    @synchronized(_ownerHeap) {
        if (!self.handle || (_aliasable && !self.deferAliasRelease)) return NO;
        if (![resources containsObject:self]) {
            [resources addObject:self];
            _pins++;
        }
        return YES;
    }
}
// Called with the heap locked. No handle is ever rebound to new storage.
- (BOOL)reclaimable { return _aliasable && !_pins && !_reservationReturned && self.handle && !self.declared; }
// A pin or a declaration keeps the GPU object alive through completion. Under
// pressure an explicitly aliasable private resource can lend its bytes even
// while an earlier submit is queued: placement writes no bytes over them, and
// the application orders the GPU work of both.
- (BOOL)canYield {
    return _aliasable && !_reservationReturned && self.handle && self.canReturnReservation;
}
// Called with the heap locked. A buffer whose address left the process is
// kept until its bytes are needed: its release can wait for unrelated
// commits, and until then only returning the reservation frees them.
- (void)discardRetired {
    if (!_aliasable || _pins || !self.handle || self.deferAliasRelease || _returning ||
        (self.firstExport && !_reservationReturned && self.canReturnReservation) || self.declared) return;
    [self discardHandle];
    [_ownerHeap forgetAlias:self];
}
- (void)discardHandle {
    [self releaseHandle];
}
// Only a buffer made aliasable while pinned has anything left to do here. The
// count and the flag are sequentially consistent: of this and makeAliasable,
// at least one sees the other's store and releases the handle under the lock.
- (void)unpin {
    NSUInteger pins = atomic_load(&_pins);
    while (pins && !atomic_compare_exchange_weak(&_pins, &pins, pins - 1)) {}
    if (!atomic_load(&_aliasable) || self.deferAliasRelease) return;
    @synchronized(_ownerHeap) {
        [self discardRetired];
    }
}
- (void)makeAliasable {
    if (!_ownerHeap) return;
    @synchronized(_ownerHeap) {
        if (_aliasable) return;
        _retiredAt = atomic_load(&RNVOpened);
        _aliasable = YES;
        // An older declaration keeps what it holds, but subsequent declarations
        // must never extend the lifetime of a retired buffer.
        [_ownerHeap retireBuffer:self];
        if (self.handle) RNVAliasHeld(_ownerHeap);
        [_ownerHeap registerAlias:self];
        [self discardRetired];
    }
}
- (BOOL)isAliasable {
    return atomic_load(&_aliasable);
}
- (NSUInteger)allocatedSize {
    return 0;
}
@end

typedef BOOL (^RNVUpload)(void);

// Borrow workers for one capture at a time. Other committers continue locally.
static dispatch_semaphore_t RNVCaptureTeam(void) {
    static dispatch_semaphore_t team;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ team = dispatch_semaphore_create(1); });
    return team;
}
typedef void (^RNVDeallocator)(void *, NSUInteger);
// Keep up to 32 dirty ranges. On highly fragmented updates merge the
// nearest neighbors, preserving large unchanged gaps between distant writes.
enum { RNVPageBytes = RNVDirtyPageBytes, RNVMaxSpans = 32 };
static NSUInteger RNVChangedSpans(const uint8_t *current, const uint8_t *old, NSUInteger length,
                                  NSRange spans[RNVMaxSpans + 1], const uint8_t *dirty,
                                  NSIndexSet *notified) {
    if (!old) {
        spans[0] = NSMakeRange(0, length);
        return 1;
    }
    NSUInteger count = 0;
    NSUInteger pages = RNVDirtyPageCount(length);
    for (NSUInteger page = notified ? notified.firstIndex : 0; page < pages;
         page = notified ? [notified indexGreaterThanIndex:page] : page + 1) {
        NSUInteger start = page * RNVPageBytes;
        NSUInteger n = MIN(length - start, RNVPageBytes);
        if (!dirty && !notified && page % 16 == 0 && pages - page >= 16) {
            NSUInteger coarse = MIN(length - start, 16 * RNVPageBytes);
            if (!memcmp(current + start, old + start, coarse)) {
                page += 15;
                continue;
            }
        }
        if (dirty ? !dirty[page] : !memcmp(current + start, old + start, n)) continue;
        if (count && NSMaxRange(spans[count - 1]) == start) {
            spans[count - 1].length += n;
            continue;
        }
        spans[count++] = NSMakeRange(start, n);
        if (count <= RNVMaxSpans) continue;
        NSUInteger nearest = 0, gap = NSUIntegerMax;
        for (NSUInteger i = 1; i < count; i++) {
            NSUInteger delta = spans[i].location - NSMaxRange(spans[i - 1]);
            if (delta < gap) {
                nearest = i;
                gap = delta;
            }
        }
        spans[nearest - 1].length = NSMaxRange(spans[nearest]) - spans[nearest - 1].location;
        memmove(spans + nearest, spans + nearest + 1, (count - nearest - 1) * sizeof(*spans));
        count--;
    }
    for (NSUInteger i = 0; i < count; i++) {
        NSUInteger start = spans[i].location, end = NSMaxRange(spans[i]);
        while (start < end && current[start] == old[start])
            start++;
        while (end > start && current[end - 1] == old[end - 1])
            end--;
        spans[i] = NSMakeRange(start, end - start);
    }
    return count;
}
// One entry per known destination, plus a compact row description for
// padded texture copies. An unknown write supersedes all known ranges for
// that buffer in this segment, regardless of the order of the commands.
@class RNVBuffer;
typedef struct {
    NSUInteger offset, width, pitch, rows;
} RNVWrittenSpan;
@interface RNVOutputs : NSObject {
    NSMapTable<RNVBuffer *, id> *_writes;
    NSMutableSet<RNVBuffer *> *_indirectReads;
}
@property BOOL writesIndirectly;
@property(readonly) BOOL needsReadback;
- (void)indirectWritesExcept:(NSSet<RNVBuffer *> *)reads;
- (void)considerIndirectTarget:(RNVBuffer *)buffer;
- (void)addObject:(RNVBuffer *)buffer;
- (void)write:(RNVBuffer *)buffer offset:(NSUInteger)offset size:(NSUInteger)size;
- (void)write:(RNVBuffer *)buffer rows:(RNVWrittenSpan)span;
- (void)merge:(RNVOutputs *)other;
- (void)traceWriteCandidates:(uint64_t)command at:(uint64_t)stamp;
- (NSArray<RNVBuffer *> *)targets;
- (BOOL)readBack;
@end

typedef struct {
    NSUInteger start, end, first, limit;
    BOOL dense;
} RNVReadWindow;

static int RNVCompareWrittenSpans(const void *left, const void *right) {
    NSUInteger a = ((const RNVWrittenSpan *)left)->offset, b = ((const RNVWrittenSpan *)right)->offset;
    return (a > b) - (a < b);
}

// At most 32 disjoint windows before transfer-size splitting. In particular
// a padded two-dimensional copy never becomes thousands of IPC requests.
// A merged gap is only read into scratch, never applied to the user's bytes.
static NSUInteger RNVReadWindows(RNVWrittenSpan *spans, NSUInteger count, RNVReadWindow *windows) {
    if (count > 1) qsort(spans, count, sizeof(*spans), RNVCompareWrittenSpans);
    NSUInteger n = 0;
    for (NSUInteger i = 0; i < count; ++i) {
        RNVWrittenSpan s = spans[i];
        NSUInteger end = s.offset + (s.rows - 1) * s.pitch + s.width;
        BOOL dense = s.rows == 1 || s.pitch == s.width;
        if (n && s.offset <= windows[n - 1].end) {
            RNVReadWindow *last = &windows[n - 1];
            last->end = MAX(last->end, end);
            last->limit = i + 1;
            last->dense &= dense;
            continue;
        }
        windows[n++] = (RNVReadWindow){s.offset, end, i, i + 1, dense};
        if (n <= RNVMaxSpans) continue;
        NSUInteger nearest = 0, gap = NSUIntegerMax;
        for (NSUInteger j = 1; j < n; ++j) {
            NSUInteger distance = windows[j].start - windows[j - 1].end;
            if (distance < gap) {
                nearest = j;
                gap = distance;
            }
        }
        windows[nearest - 1].end = windows[nearest].end;
        windows[nearest - 1].limit = windows[nearest].limit;
        windows[nearest - 1].dense = NO;
        --n;
        memmove(windows + nearest, windows + nearest + 1, (n - nearest) * sizeof(*windows));
    }
    return n;
}

// Buffers may be used as rings. A later CPU update can already be queued
// when the preceding command publishes its GPU writes. Keep each queued
// delta alive through its upload, without retaining its command or buffer.
@interface RNVPendingWrite : NSObject
@property NSUInteger offset;
@property uint64_t order;
@property(strong) NSMutableData *bytes;
@property(strong) NSMutableData *before;
@end
@implementation RNVPendingWrite
@end

// Fold new GPU bytes into gaps in a queued transfer. Changes made by
// that transfer still take precedence over earlier GPU writes. The next
// queued transfer, if any, must see that same order.
static void RNVRebaseWrite(RNVPendingWrite *write, uint8_t *incoming, NSUInteger start, NSUInteger length) {
    NSUInteger lo = MAX(start, write.offset);
    NSUInteger hi = MIN(start + length, write.offset + write.bytes.length);
    if (lo >= hi) return;
    uint8_t *latest = incoming + (lo - start);
    uint8_t *frozen = (uint8_t *)write.bytes.mutableBytes + (lo - write.offset);
    if (!write.before) {
        memcpy(latest, frozen, hi - lo);
        return;
    }
    uint8_t *before = (uint8_t *)write.before.mutableBytes + (lo - write.offset);
    for (NSUInteger i = 0; i < hi - lo; ++i) {
        if (before[i] == frozen[i]) {
            before[i] = frozen[i] = latest[i];
        } else {
            latest[i] = frozen[i];
        }
    }
}

static void RNVPublishBytes(uint8_t *mapping, uint8_t *shadow, uint8_t *incoming, NSUInteger start,
                            NSUInteger length, NSArray<RNVPendingWrite *> *pending) {
    for (RNVPendingWrite *write in pending) RNVRebaseWrite(write, incoming, start, length);
    if (!shadow) {
        memcpy(mapping + start, incoming, length);
        return;
    }
    for (NSUInteger i = 0; i < length; i += RNVPageBytes) {
        NSUInteger n = MIN(length - i, RNVPageBytes);
        uint8_t *previous = shadow + start + i;
        const uint8_t *gpu = incoming + i;
        if (!memcmp(previous, gpu, n)) continue;
        // The application owns the mapped pointer outside this lock. Do
        // not store to unchanged bytes, even inside a coalesced transfer.
        // CPU updates not yet frozen remain dirty for the next snapshot.
        uint8_t *current = mapping + start + i;
        for (NSUInteger j = 0; j < n; ++j) {
            if (previous[j] != gpu[j] && current[j] == previous[j]) current[j] = gpu[j];
        }
        memcpy(previous, gpu, n);
    }
}

enum { RNVReadWindowBytes = 32u << 20, RNVReadThreshold = 1u << 20 };
typedef struct {
    uint8_t *mapping;
    NSUInteger initialized;
} RNVInitialRead;

// A newly mapped heap may already contain data. Seed the server's view
// with this first transfer. If a prior map attempt failed partway through,
// force one ordinary read to obtain a complete baseline before exposing it.
static void RNVInitializeRun(void *context, uint64_t offset, uint8_t *bytes, size_t length) {
    RNVInitialRead *p = context;
    if (p->initialized == offset && p->mapping + offset == bytes) p->initialized += length;
}
static BOOL RNVReadInitial(uint64_t handle, uint8_t *memory, NSUInteger length) {
    RNVInitialRead initial = {.mapping = memory};
    for (NSUInteger pos = 0; pos < length; pos += RNVReadWindowBytes) {
        NSUInteger size = MIN(length - pos, RNVReadWindowBytes);
        if (!RNMReadDirtyBuffer(handle, pos, size, memory + pos, RNVInitializeRun, &initial)) return NO;
        if (initial.initialized != pos + size) return RNMReadBuffer(handle, 0, memory, length);
    }
    return YES;
}

// These fields contain session-local protocol IDs, never pointers or contents.
// Keep timestamps off the hot path when tracing is disabled.
typedef struct {
    uint64_t scanStart, scanEnd, flags, changed, prepared, spans, counting;
} RNVBufferSample;

static uint64_t RNVCountChanges(const uint8_t *current, const uint8_t *previous, NSUInteger length) {
    // Count only on spans already found to differ, before advancing the
    // shadow. Interior unchanged bytes and coalesced gaps are excluded.
    uint64_t result = 0;
    for (NSUInteger i = 0; i < length; ++i) result += current[i] != previous[i];
    return result;
}

@class RNVEvent;
@interface RNVBuffer : RNVResource <MTLBuffer> {
    void *_mapping;
    _Atomic uint64_t _deviceAddress;
    uint64_t _writeSequence;
    NSHashTable<RNVPendingWrite *> *_pendingWrites;
    NSObject *_readbackLock;
    NSMutableIndexSet *_modifiedPages;
    uint8_t *_dirtyPages;
    _Atomic bool _indirectTarget;
@package
    NSUInteger _length;
    BOOL _direct, _staged;
    _Atomic bool _cpuVisible;
    // Posted and read back GPU writes of an asynchronous session. The first
    // belongs to the submission queue, the event counts the second.
    uint64_t _writesPosted;
    _Atomic uint64_t _writesRead;
    RNVEvent *_written;
    RNPlaceRecord *_placement;   // nil unless the placement diagnostic lists this buffer.
    // The video memory copy. Never set outside a session with twins.
    _Atomic uint8_t _twinState;
    _Atomic uint64_t _twinAddress;
    uint64_t _twinShare;         // the tracked block, once watched
    size_t _twinOffset;
}
- (uint64_t)makeTwin:(BOOL)wantAddress;
- (void)list;
- (void)forgetContents;
@property BOOL indirectTarget;
// The mapping is the renderer's memory: no shadow, scan, upload or readback.
@property(readonly) BOOL direct;
@property(readonly) BOOL hasFrozenEdits;
- (void)adoptSharedMemory;
@property BOOL hasLinearView;
@property(nonatomic) NSUInteger length;
- (void)useExternalMapping:(void *)bytes;
@property BOOL deviceInitialized;
@property(copy) RNVDeallocator releaseMapping;
@property(strong) NSMutableData *shadow;
- (RNVUpload)snapshot;
- (RNVUpload)snapshotWithParallelScan:(BOOL)parallel capture:(uint64_t)capture;
- (RNVUpload)freezeEdits:(BOOL)parallel sample:(RNVBufferSample *)sample;
- (BOOL)readBack;
- (BOOL)readBackWrites:(NSMutableData *)writes;
- (void)publish:(uint8_t *)bytes offset:(NSUInteger)offset size:(NSUInteger)size;
@end
static id<MTLTexture> RNVLinearView(RNVBuffer *buffer, MTLTextureDescriptor *d,
                                     NSUInteger offset, NSUInteger pitch) __attribute__((ns_returns_retained));
static void RNVPublishRun(void *context, uint64_t offset, uint8_t *bytes, size_t length) {
    [(__bridge RNVBuffer *)context publish:bytes offset:offset size:length];
}

// ---- Twins --------------------------------------------------------------
// Video memory copies of shared buffers that shaders read. Shared memory stays
// the master. The CPU's writes are tracked and sent as GPU copies (op 68) that
// precede the next work posted.
//
// Why no work runs without its bytes: a commit collects before its command
// buffer reaches the submission queue, and a whole collect holds RNVTwinLock.
// Bytes that another thread's collect took are therefore in the list before
// ours returns. The list is global and leaves only through the submission
// queue, which is serial, immediately ahead of an op 12 or 65. So our records
// are either still there when our work is posted, or went ahead of earlier work.
enum { RNVTwinNever, RNVTwinWanted, RNVTwinAsked, RNVTwinKnown, RNVTwinRefused };
enum { RNVArenaBytes = 16u << 20, RNVTwinRow = 49 };
typedef struct { size_t offset, length; uint64_t handle; } RNVWatched;
typedef struct RNVRegion {
    struct RNVRegion *next;
    uint64_t share;
    RNTRegion *track;
    // Watched buffers by offset, and the furthest end up to each of them.
    RNVWatched *items;
    size_t *reach, count, capacity;
} RNVRegion;
// RNVFlushLock orders the send of the list against the release of a buffer it
// names. It is taken first. Neither is held by the reader across a wait.
static pthread_mutex_t RNVFlushLock = PTHREAD_MUTEX_INITIALIZER, RNVTwinLock = PTHREAD_MUTEX_INITIALIZER;
static RNVRegion *RNVRegions;
static RNMRefreshRecord *RNVRecords, *RNVSpare;
static size_t RNVRecordCount, RNVRecordCapacity, RNVSpareCapacity;
static _Atomic bool RNVRecordsPending, RNVTwinActive;
static uint64_t RNVTicket, RNVTwinFaults, RNVArenaBuffer;
static _Atomic uint64_t RNVTwinSent;
static uint8_t *RNVArena;
// Submission queue only: the newest ticket sent whose serial is not known yet.
static uint64_t RNVCarriedTicket;
static void RNVInstallEvents(void);

static BOOL RNVTwinStart(void) {
    static BOOL started;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ started = RNTStart(); });
    return started;
}
// Caller holds RNVTwinLock.
static RNVRegion *RNVRegionFor(uint64_t share) {
    RNVRegion *region = RNVRegions;
    while (region && region->share != share) region = region->next;
    return region;
}
// The first watched buffer at or after offset.
static size_t RNVWatchedFrom(const RNVRegion *region, size_t offset) {
    size_t low = 0, high = region->count;
    while (low < high) {
        const size_t middle = (low + high) / 2;
        if (region->items[middle].offset < offset) low = middle + 1;
        else high = middle;
    }
    return low;
}
// The first watched buffer that can end after offset. Buffers may alias.
static size_t RNVWatchedReaching(const RNVRegion *region, size_t offset) {
    size_t low = 0, high = region->count;
    while (low < high) {
        const size_t middle = (low + high) / 2;
        if (region->reach[middle] <= offset) low = middle + 1;
        else high = middle;
    }
    return low;
}
static void RNVReachFrom(RNVRegion *region, size_t i) {
    for (; i < region->count; ++i)
        region->reach[i] = MAX(i ? region->reach[i - 1] : 0, region->items[i].offset + region->items[i].length);
}
// One shared buffer of our own for the tracker's copies of hot pages.
static void RNVTwinArena(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const uint64_t buffer = RNMCreateBuffer(RNVArenaBytes, MTLStorageModeShared);
        void *base = buffer ? RNMBufferContents(buffer) : NULL;
        if (!base) {
            if (buffer) RNMRelease(buffer);
            return;
        }
        pthread_mutex_lock(&RNVTwinLock);
        RNVArena = base;
        RNVArenaBuffer = buffer;
        RNTArena(base, RNVArenaBytes);
        pthread_mutex_unlock(&RNVTwinLock);
    });
}
// Tracks the block of a shared buffer. Without this there must be no twin:
// the renderer would bind a copy that nobody refreshes.
static BOOL RNVTwinAttach(uint64_t handle, uint64_t *share, size_t *offset) {
    void *base;
    size_t length;
    uint8_t *contents = RNMBufferContents(handle);
    if (!contents || !RNVTwinStart() || !RNMBufferBlock(handle, share, &base, &length)) return NO;
    *offset = (size_t)(contents - (uint8_t *)base);
    RNVInstallEvents(); // before a region exists that an UNSHARED could name
    pthread_mutex_lock(&RNVTwinLock);
    RNVRegion *region = RNVRegionFor(*share);
    if (!region && (region = calloc(1, sizeof(*region)))) {
        region->share = *share;
        region->track = RNTAttach(base, length);
        if (region->track) {
            region->next = RNVRegions;
            RNVRegions = region;
            atomic_store(&RNVTwinActive, true);
        } else {
            free(region);
            region = NULL;
        }
    }
    pthread_mutex_unlock(&RNVTwinLock);
    if (region) RNVTwinArena();
    return region != NULL;
}
static void RNVTwinWatch(uint64_t share, uint64_t handle, size_t offset, size_t length) {
    pthread_mutex_lock(&RNVTwinLock);
    RNVRegion *region = RNVRegionFor(share);
    if (region) {
        if (region->count == region->capacity) {
            const size_t capacity = region->capacity ? region->capacity * 2 : 16;
            RNVWatched *items = realloc(region->items, capacity * sizeof(*items));
            if (items) region->items = items;
            size_t *reach = realloc(region->reach, capacity * sizeof(*reach));
            if (reach) region->reach = reach;
            if (!items || !reach) [NSException raise:NSMallocException format:@"Ready Metal cannot track buffers"];
            region->capacity = capacity;
        }
        const size_t i = RNVWatchedFrom(region, offset);
        memmove(region->items + i + 1, region->items + i, (region->count - i) * sizeof(*region->items));
        region->items[i] = (RNVWatched){offset, length, handle};
        region->count++;
        RNVReachFrom(region, i);
        RNTWatch(region->track, offset, length);
    }
    pthread_mutex_unlock(&RNVTwinLock);
}
// Every byte counts as changed again. Watched once more and then once less, so
// that the watch never ends: ending it would forget what the GPU writes.
static void RNVTwinAgain(uint64_t share, size_t offset, size_t length) {
    pthread_mutex_lock(&RNVTwinLock);
    RNVRegion *region = RNVRegionFor(share);
    if (region) {
        RNTWatch(region->track, offset, length);
        RNTUnwatch(region->track, offset, length);
    }
    pthread_mutex_unlock(&RNVTwinLock);
}
// The buffer is going away, before its release reaches the renderer: no record
// still in the list may name it.
static void RNVTwinForget(uint64_t share, uint64_t handle, size_t offset) {
    pthread_mutex_lock(&RNVFlushLock);
    pthread_mutex_lock(&RNVTwinLock);
    RNVRegion *region = RNVRegionFor(share);
    if (region) {
        size_t i = RNVWatchedFrom(region, offset);
        while (i < region->count && region->items[i].offset == offset && region->items[i].handle != handle) ++i;
        if (i < region->count && region->items[i].handle == handle) {
            const size_t length = region->items[i].length;
            memmove(region->items + i, region->items + i + 1, (region->count - i - 1) * sizeof(*region->items));
            region->count--;
            RNVReachFrom(region, i);
            RNTUnwatch(region->track, offset, length); // watches are counted
        }
    }
    size_t kept = 0;
    for (size_t i = 0; i < RNVRecordCount; ++i)
        if (RNVRecords[i].source != handle && RNVRecords[i].destination != handle) RNVRecords[kept++] = RNVRecords[i];
    RNVRecordCount = kept;
    pthread_mutex_unlock(&RNVTwinLock);
    pthread_mutex_unlock(&RNVFlushLock);
}
static void RNVTwinUnshared(void *context, uint64_t share) {
    pthread_mutex_lock(&RNVTwinLock);
    for (RNVRegion **link = &RNVRegions; *link; link = &(*link)->next) {
        RNVRegion *region = *link;
        if (region->share != share) continue;
        *link = region->next;
        RNTDetach(region->track);
        free(region->items);
        free(region->reach);
        free(region);
        break;
    }
    pthread_mutex_unlock(&RNVTwinLock);
}
// Where the GPU writes, the tracker cannot tell the CPU's stores from the bytes
// alone. Rare: the renderer names each part of a twin once.
static void RNVTwinWritten(void *context, uint64_t handle, uint64_t offset, uint64_t length) {
    pthread_mutex_lock(&RNVTwinLock);
    for (RNVRegion *region = RNVRegions; region; region = region->next)
        for (size_t i = 0; i < region->count; ++i) {
            const RNVWatched *item = &region->items[i];
            if (item->handle != handle || offset >= item->length) continue;
            RNTExternal(region->track, item->offset + (size_t)offset, (size_t)MIN(length, item->length - offset));
        }
    pthread_mutex_unlock(&RNVTwinLock);
}
typedef struct { const RNVRegion *region; uint64_t runs, bytes; } RNVCollection;
static void RNVAddRecord(RNMRefreshRecord record) {
    if (RNVRecordCount) {
        RNMRefreshRecord *last = &RNVRecords[RNVRecordCount - 1];
        if (last->source == record.source && last->destination == record.destination &&
            last->sourceOffset + last->length == record.sourceOffset &&
            last->destinationOffset + last->length == record.destinationOffset) {
            last->length += record.length;
            return;
        }
    }
    if (RNVRecordCount == RNVRecordCapacity) {
        const size_t capacity = RNVRecordCapacity ? RNVRecordCapacity * 2 : 256;
        RNMRefreshRecord *records = realloc(RNVRecords, capacity * sizeof(*records));
        if (!records) [NSException raise:NSMallocException format:@"Ready Metal cannot refresh buffers"];
        RNVRecords = records;
        RNVRecordCapacity = capacity;
    }
    RNVRecords[RNVRecordCount++] = record;
}
// Cuts one changed run of a block to the buffers watched in it.
static void RNVTwinRun(void *context, RNTRun run) {
    RNVCollection *collection = context;
    const RNVRegion *region = collection->region;
    const size_t end = run.offset + run.length;
    for (size_t i = RNVWatchedReaching(region, run.offset); i < region->count && region->items[i].offset < end; ++i) {
        const RNVWatched *item = &region->items[i];
        const size_t first = MAX(run.offset, item->offset), last = MIN(end, item->offset + item->length);
        if (first >= last) continue;
        RNMRefreshRecord record = {item->handle, item->handle, first - item->offset, first - item->offset,
                                   last - first};
        if (run.from) {
            record.source = RNVArenaBuffer;
            record.sourceOffset = (uint64_t)((const uint8_t *)run.from - RNVArena) + (first - run.offset);
        }
        RNVAddRecord(record);
        collection->runs++;
        collection->bytes += record.length;
    }
}
static void RNVTwinCollect(void) {
    if (!atomic_load_explicit(&RNVTwinActive, memory_order_acquire)) return;
    const uint64_t started = RNPNow();
    RNVCollection all = {0};
    uint64_t regions = 0;
    pthread_mutex_lock(&RNVTwinLock);
    for (RNVRegion *region = RNVRegions; region; region = region->next) {
        if (!region->count) continue;
        const uint64_t before = all.runs;
        all.region = region;
        RNTCollect(region->track, ++RNVTicket, RNVTwinRun, &all);
        regions += all.runs != before;
    }
    if (RNVRecordCount) atomic_store_explicit(&RNVRecordsPending, true, memory_order_release);
    atomic_fetch_add_explicit(&RNVTwinSent, all.bytes, memory_order_relaxed);
    if (started && all.runs) {
        const uint64_t faults = RNTReadStats().faults;
        RNPRecord(RNVTwinRow, started, RNPNow(), regions, all.runs, all.bytes, faults - RNVTwinFaults);
        RNVTwinFaults = faults;
    }
    pthread_mutex_unlock(&RNVTwinLock);
}
uint64_t RNMTwinBytes(void) { return atomic_load_explicit(&RNVTwinSent, memory_order_relaxed); }
// Submission queue only, immediately before an op 12 or 65.
static BOOL RNVTwinFlush(void) {
    if (!atomic_load_explicit(&RNVRecordsPending, memory_order_acquire)) return YES;
    pthread_mutex_lock(&RNVFlushLock);
    pthread_mutex_lock(&RNVTwinLock);
    RNMRefreshRecord *records = RNVRecords;
    const size_t count = RNVRecordCount, capacity = RNVRecordCapacity;
    RNVRecords = RNVSpare;
    RNVRecordCapacity = RNVSpareCapacity;
    RNVSpare = records;
    RNVSpareCapacity = capacity;
    RNVRecordCount = 0;
    atomic_store_explicit(&RNVRecordsPending, false, memory_order_relaxed);
    const uint64_t ticket = RNVTicket;
    pthread_mutex_unlock(&RNVTwinLock);
    const BOOL ok = !count || RNMRefresh(records, count);
    pthread_mutex_unlock(&RNVFlushLock);
    RNVCarriedTicket = ticket;
    return ok;
}
// The one test on the binding paths.
static inline void RNVNeedsTwin(__unsafe_unretained RNVBuffer *buffer) {
    if (__builtin_expect(atomic_load_explicit(&buffer->_twinState, memory_order_acquire) == RNVTwinWanted, 0))
        [buffer makeTwin:NO];
}
@implementation RNVBuffer
- (BOOL)canReturnReservation {
    RNVHeap *heap = self.ownerHeap;
    return heap && heap.type == MTLHeapTypeAutomatic && heap.storageMode == MTLStorageModePrivate;
}
- (NSUInteger)allocatedSize {
    return self.ownerHeap ? self.heapAllocation : _length;
}
- (BOOL)indirectTarget {
    return atomic_load_explicit(&_indirectTarget, memory_order_relaxed);
}
// Never cleared: an exported address stays in whatever table received it.
- (void)setIndirectTarget:(BOOL)value {
    // Read first: encoders on several threads repeat this for one buffer.
    if (!value || self.indirectTarget ||
        atomic_exchange_explicit(&_indirectTarget, true, memory_order_relaxed)) return;
    if (!_direct && self.storageMode != MTLStorageModePrivate)
        atomic_fetch_add_explicit(&RNVAddressedBuffers, 1, memory_order_relaxed);
}
- (BOOL)hasFrozenEdits {
    @synchronized(self) {
        return _pendingWrites.count != 0;
    }
}
- (void)adoptSharedMemory {
    if (self.storageMode == MTLStorageModePrivate) return;
    void *bytes = RNMAsyncSupported() && self.handle ? RNMBufferContents(self.handle) : NULL;
    if (!bytes) {
        [self countStaged];
        return;
    }
    _mapping = bytes;
    _direct = YES;
    if (RNMTwinSupported()) atomic_store(&_twinState, RNVTwinWanted);
}
// A shader is going to read this buffer. Zero is no twin, or no address asked.
- (uint64_t)makeTwin:(BOOL)wantAddress {
    @synchronized(self) {
        const uint8_t state = atomic_load_explicit(&_twinState, memory_order_relaxed);
        if (state == RNVTwinKnown) return atomic_load(&_twinAddress);
        if (state == RNVTwinNever || state == RNVTwinRefused || (state == RNVTwinAsked && !wantAddress)) return 0;
        const uint64_t handle = self.handle;
        if (!handle) return 0;
        uint64_t share = _twinShare, address = 0;
        size_t offset = _twinOffset;
        if (!share && !RNVTwinAttach(handle, &share, &offset)) {
            atomic_store_explicit(&_twinState, RNVTwinRefused, memory_order_release);
            return 0;
        }
        _twinShare = share;
        _twinOffset = offset;
        // Watched before the twin exists: what the GPU writes may be named at once.
        if (state != RNVTwinAsked) RNVTwinWatch(share, handle, offset, _length);
        if (wantAddress) {
            address = RNMTwin(handle);
        } else if (!RNMTwinPosted(handle)) {
            RNVTwinForget(share, handle, offset);
            return 0;
        }
        if (wantAddress && !address) {
            RNVTwinForget(share, handle, offset);
            atomic_store_explicit(&_twinState, RNVTwinRefused, memory_order_release);
            return 0;
        }
        // Records collected before the twin existed were ignored, also those of
        // an earlier request that found no room. Records still in the list stay:
        // committed work may be owed them.
        RNVTwinAgain(share, offset, _length);
        if (state == RNVTwinAsked) RNVTwinCollect();
        if (address) {
            if (!self.firstExport) self.firstExport = RNVFirstExport();
            atomic_store_explicit(&_twinAddress, address, memory_order_release);
        }
        atomic_store_explicit(&_twinState, address ? RNVTwinKnown : RNVTwinAsked, memory_order_release);
        return address;
    }
}
// A heap member's twin is tracked until the renderer's release: a declared
// command may not have been posted yet.
- (void)releaseHandle {
    const uint64_t handle = self.handle, share = _twinShare;
    _twinShare = 0;
    if (share && handle && self.ownerHeap) {
        const BOOL held = self.holdsAlias;
        self.handle = 0;
        RNVReleaseHandle((RNVExport){handle, self.firstExport, _retiredAt, share, _twinOffset});
        if (held) RNVAliasGone(self.ownerHeap);
        return;
    }
    if (share) RNVTwinForget(share, handle, _twinOffset);
    [super releaseHandle];
}
- (void)list {
    _placement = RNPLBuffer(self.handle, _length, self.ownerHeap.handle, self.resourceOptions, _direct ? _mapping : NULL);
}
// A heap buffer learns its heap when the heap adopts it.
- (void)setOwnerHeap:(RNVHeap *)heap {
    [super setOwnerHeap:heap];
    [self list];
}
// The runtime's own initialization is no use of `contents` by the game.
- (void)forgetContents {
    if (_placement) atomic_store(&_placement->contents, false);
}
- (void)countStaged {
    if (_staged || self.storageMode == MTLStorageModePrivate) return;
    _staged = YES;
    atomic_fetch_add_explicit(&RNVStagedBuffers, 1, memory_order_relaxed);
}
- (void)dealloc {
    if (_placement) atomic_store(&_placement->dead, true);
    if (self.indirectTarget && !_direct && self.storageMode != MTLStorageModePrivate)
        atomic_fetch_sub_explicit(&RNVAddressedBuffers, 1, memory_order_relaxed);
    free(_dirtyPages);
    if (_staged) atomic_fetch_sub_explicit(&RNVStagedBuffers, 1, memory_order_relaxed);
    if (_direct) return;
    if (_releaseMapping)
        _releaseMapping(_mapping, _length);
    else
        free(_mapping);
}
- (MTLGPUAddress)gpuAddress {
    // Shaders that reach a twinned buffer through its address read the twin.
    const uint8_t twin = atomic_load_explicit(&_twinState, memory_order_acquire);
    if (twin != RNVTwinNever && twin != RNVTwinRefused && !atomic_load(&_aliasable)) {
        const uint64_t copy = twin == RNVTwinKnown ? atomic_load_explicit(&_twinAddress, memory_order_acquire)
                                                   : [self makeTwin:YES];
        if (copy) {
            self.indirectTarget = YES;
            return copy;
        }
    }
    uint64_t address = atomic_load(&_aliasable) ? 0 : RNVShaderValue(self, &_deviceAddress, YES);
    if (address) self.indirectTarget = YES;
    return address;
}
- (id<MTLBuffer>)remoteStorageBuffer {
    return nil;
}
- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)device {
    return nil;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)pitch {
    return RNVLinearView(self,d,offset,pitch);
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range {
}
- (void)removeAllDebugMarkers {
}
- (void *)contents {
    if (self.storageMode == MTLStorageModePrivate) return NULL;
    if (_placement && !atomic_load_explicit(&_placement->contents, memory_order_relaxed))
        atomic_store(&_placement->contents, true);
    if (_direct) return self.isAliasable ? NULL : _mapping;
    @synchronized(self) {
        if (self.isAliasable) return NULL;
        if (!_mapping) {
            void *memory = calloc(1, _length);
            if (!memory) return NULL;
            // The renderer guarantees zero initialization. A first map of
            // fresh storage therefore requires no transfer from the GPU.
            if (_deviceInitialized) {
                BOOL ok = self.ownerHeap && _length >= RNVReadThreshold
                    ? RNVReadInitial(self.handle, memory, _length)
                    : RNMReadBuffer(self.handle, 0, memory, _length);
                if (!ok) {
                    free(memory);
                    return NULL;
                }
            }
            _mapping = memory;
            _shadow = _deviceInitialized ? [NSMutableData dataWithBytes:memory length:_length]
                                         : [NSMutableData dataWithLength:_length];
            atomic_store_explicit(&_cpuVisible, true, memory_order_release);
            RNVHeap *heap = self.ownerHeap;
            if (heap) atomic_fetch_add_explicit(&heap->_cpuMappingGeneration, 1, memory_order_release);
        }
        return _mapping;
    }
}
- (void)useExternalMapping:(void *)bytes {
    [self countStaged];
    _mapping = bytes;
    atomic_store_explicit(&_cpuVisible, true, memory_order_release);
}
- (void)didModifyRange:(NSRange)range {
    if (!RNVWithin(range.location, range.length, _length))
        [NSException raise:NSRangeException format:@"Invalid Ready Metal buffer range"];
    // Only Managed storage requires explicit CPU notifications. Shared and
    // external pointers may be edited indefinitely without another API call.
    if (!range.length || self.storageMode != MTLStorageModeManaged || _releaseMapping || _direct) return;
    @synchronized(self) {
        if (!_modifiedPages) _modifiedPages = [NSMutableIndexSet new];
        NSUInteger first = range.location / RNVPageBytes;
        [_modifiedPages addIndexesInRange:NSMakeRange(first, RNVDirtyPageCount(NSMaxRange(range)) - first)];
    }
}
// Freeze edits on the submitting thread. Later snapshots can overlap
// these ranges but cannot change the edits captured here.
- (RNVUpload)snapshot {
    return [self snapshotWithParallelScan:NO capture:0];
}
- (RNVUpload)snapshotWithParallelScan:(BOOL)parallel capture:(uint64_t)capture {
    uint64_t stamp = RNPNow();
    if (!stamp) return [self freezeEdits:parallel sample:NULL];
    RNVBufferSample sample = {0};
    RNVUpload upload = [self freezeEdits:parallel sample:&sample];
    uint64_t end = RNPClock();
    if (sample.scanStart) {
        uint64_t handle = self.handle;
        RNPRecord(40, stamp, end, handle, self.ownerHeap.handle, _length, sample.flags);
        RNPRecord(41, stamp, end, handle, sample.changed, sample.prepared, sample.spans);
        RNPRecord(42, stamp, end, handle, capture, sample.scanStart, sample.scanEnd);
        if (sample.counting) RNPRecord(45, stamp, end, handle, capture, sample.counting, 0);
    }
    return upload;
}
- (RNVUpload)freezeEdits:(BOOL)parallel sample:(RNVBufferSample *)sample {
    @synchronized(self) {
        if (!_mapping || _direct) return nil;
        uint8_t *current = _mapping, *previous = _shadow.mutableBytes;
        NSRange spans[RNVMaxSpans + 1];
        if (sample) {
            sample->flags = self.storageMode | (_releaseMapping ? 4 : 0) |
                (self.indirectTarget ? 8 : 0) | (self.hasLinearView ? 16 : 0) |
                (_modifiedPages ? 32 : 0) | (!previous ? 64 : 0);
            if (!previous) sample->changed = UINT64_MAX;
            sample->scanStart = RNPClock();
        }
        if (previous && _modifiedPages && !_modifiedPages.count) {
            if (sample) sample->scanEnd = sample->scanStart;
            return nil;
        }
        uint8_t *dirty = NULL;
        if (parallel && previous && !_modifiedPages && !_releaseMapping && _length >= RNVDirtyParallelThreshold) {
            if (!_dirtyPages) _dirtyPages = malloc(RNVDirtyPageCount(_length));
            dirty = _dirtyPages;
            if (dirty) RNVDirtyComparePages(current, previous, _length, dirty);
        }
        NSUInteger count = RNVChangedSpans(current, previous, _length, spans, dirty, _modifiedPages);
        if (sample) {
            sample->scanEnd = RNPClock();
            sample->spans = count;
        }
        [_modifiedPages removeAllIndexes];
        if (!count) return nil;
        if (!_pendingWrites) _pendingWrites = [NSHashTable weakObjectsHashTable];
        NSMutableArray<RNVPendingWrite *> *writes = [NSMutableArray arrayWithCapacity:count];
        if (!_shadow) _shadow = [NSMutableData dataWithLength:_length];
        for (NSUInteger i = 0; i < count; i++) {
            NSRange range = spans[i];
            RNVPendingWrite *write = [RNVPendingWrite new];
            write.order = ++_writeSequence;
            write.offset = range.location;
            write.bytes = [NSMutableData dataWithBytes:current + range.location length:range.length];
            if (previous && range.length > 1)
                write.before = [NSMutableData dataWithBytes:previous + range.location length:range.length];
            if (sample) {
                sample->prepared += range.length;
                if (previous) {
                    const uint64_t begin = RNPClock();
                    sample->changed += RNVCountChanges(write.bytes.bytes, previous + range.location, range.length);
                    sample->counting += RNPClock() - begin;
                }
            }
            memcpy((uint8_t *)_shadow.mutableBytes + range.location, write.bytes.bytes, range.length);
            [_pendingWrites addObject:write];
            [writes addObject:write];
        }
        return ^BOOL {
            @synchronized(self) {
                RNMUploadSpan packets[RNVMaxSpans];
                NSUInteger n = 0;
                for (RNVPendingWrite *write in writes)
                    packets[n++] = (RNMUploadSpan){write.offset, write.bytes.bytes, write.bytes.length};
                BOOL ok = RNMWriteBufferBatch(self.handle, packets, n);
                for (RNVPendingWrite *write in writes) [self->_pendingWrites removeObject:write];
                if (!ok) self.shadow = nil;
                return ok;
            }
        };
    }
}
- (BOOL)readBack {
    return [self readBackWrites:nil];
}
// The publication lock is separate from the transfer lock: a later commit
// can freeze CPU edits while the older command is receiving GPU bytes.
// Collect pending deltas at publication so those edits can be rebased.
- (NSArray<RNVPendingWrite *> *)pendingWritesInOrder {
    if (!_pendingWrites.count) return nil;
    return [_pendingWrites.allObjects sortedArrayUsingComparator:^NSComparisonResult(RNVPendingWrite *a, RNVPendingWrite *b) {
        return a.order < b.order ? NSOrderedAscending : a.order > b.order ? NSOrderedDescending : NSOrderedSame;
    }];
}
- (void)publish:(uint8_t *)bytes offset:(NSUInteger)offset size:(NSUInteger)size {
    @synchronized(self) {
        RNVPublishBytes(_mapping, _shadow.mutableBytes, bytes, offset, size, [self pendingWritesInOrder]);
    }
}
- (BOOL)readBackWrites:(NSMutableData *)writes {
    NSObject *transfer;
    @synchronized(self) {
        _deviceInitialized = YES;
        if (!_mapping || _direct || self.storageMode == MTLStorageModePrivate) return YES;
        if (!_readbackLock) _readbackLock = [NSObject new];
        transfer = _readbackLock;
    }
    @synchronized(transfer) {
        BOOL dirtyRead;
        @synchronized(self) {
            dirtyRead = !writes && _shadow && _length >= RNVReadThreshold;
        }
        if (dirtyRead) {
            // Access through a GPU address can have unknown bounds.
            uint8_t *scratch = malloc(MIN(_length, RNVReadWindowBytes));
            if (!scratch) return NO;
            BOOL ok = YES;
            for (NSUInteger pos = 0; pos < _length && ok; pos += RNVReadWindowBytes)
                ok = RNMReadDirtyBuffer(self.handle, pos, MIN(_length - pos, RNVReadWindowBytes),
                                       scratch, RNVPublishRun, (__bridge void *)self);
            free(scratch);
            return ok;
        }
        RNVWrittenSpan *spans = writes.mutableBytes;
        RNVReadWindow windows[RNVMaxSpans + 1] = {{.start = 0, .end = _length, .dense = YES}};
        NSUInteger n = writes ? RNVReadWindows(spans, writes.length / sizeof(*spans), windows) : 1;
        for (NSUInteger i = 0; i < n; i++) {
            RNVReadWindow w = windows[i];
            NSUInteger length = w.end - w.start;
            // Do not receive directly into a pointer still owned by the CPU.
            NSUInteger capacity = MIN(length, w.dense ? 64u << 20 : 8u << 20);
            uint8_t *scratch = malloc(capacity);
            if (!scratch) return NO;
            for (NSUInteger pos = w.start; pos < w.end;) {
                NSUInteger next = pos + MIN(capacity, w.end - pos);
                if (!RNMReadBuffer(self.handle, pos, scratch, next - pos)) {
                    free(scratch);
                    return NO;
                }
                if (w.dense) {
                    [self publish:scratch offset:pos size:next - pos];
                } else @synchronized(self) {
                    NSArray<RNVPendingWrite *> *pending = [self pendingWritesInOrder];
                    uint8_t *shadow = _shadow.mutableBytes;
                    for (NSUInteger j = w.first; j < w.limit && spans[j].offset < next; ++j) {
                        RNVWrittenSpan s = spans[j];
                        NSUInteger row = pos > s.offset ? (pos - s.offset) / s.pitch : 0;
                        for (; row < s.rows; ++row) {
                            NSUInteger start = s.offset + row * s.pitch;
                            if (start >= next) break;
                            NSUInteger lo = MAX(pos, start), hi = MIN(next, start + s.width);
                            if (lo < hi) RNVPublishBytes(_mapping, shadow, scratch + (lo - pos), lo, hi - lo, pending);
                        }
                    }
                }
                pos = next;
            }
            free(scratch);
        }
        return YES;
    }
}
@end

@implementation RNVOutputs
- (void)traceWriteCandidates:(uint64_t)command at:(uint64_t)stamp {
    // A destination declared by a binding/mask or copy. This does not
    // imply that a shader ran or actually wrote bytes at execution time.
    for (RNVBuffer *buffer in _writes)
        RNPRecord(44, stamp, stamp, command, buffer.handle, 60, 0);
}
- (BOOL)needsReadback {
    return _writes.count || (_writesIndirectly && (!RNMAsyncSupported() ||
        atomic_load_explicit(&RNVAddressedBuffers, memory_order_relaxed)));
}
- (NSArray<RNVBuffer *> *)targets {
    return _writes ? NSAllMapTableKeys(_writes) : @[];
}
// Proofs are local to this event segment. Every encoder that can write
// through an unbound address must agree on each exclusion. Direct writes
// and explicit destinations in _writes are never removed by this filter.
- (void)indirectWritesExcept:(NSSet<RNVBuffer *> *)reads {
    if (!self.writesIndirectly) {
        self.writesIndirectly = YES;
        _indirectReads = [reads mutableCopy];
    } else if (!reads.count) {
        _indirectReads = nil;
    } else {
        [_indirectReads intersectSet:reads];
    }
}
- (void)considerIndirectTarget:(RNVBuffer *)buffer {
    if (buffer.indirectTarget && (buffer.hasLinearView || buffer.isAliasable || ![_indirectReads containsObject:buffer]))
        [self addObject:buffer];
}
- (void)merge:(RNVOutputs *)other {
    if (other.writesIndirectly) [self indirectWritesExcept:other->_indirectReads];
    for (RNVBuffer *buffer in other->_writes) {
        id ranges = [other->_writes objectForKey:buffer];
        if (ranges == NSNull.null) {
            [self addObject:buffer];
        } else {
            const RNVWrittenSpan *spans = [ranges bytes];
            for (NSUInteger i = 0; i < [ranges length] / sizeof(*spans); i++)
                [self write:buffer rows:spans[i]];
        }
    }
}
- (void)addObject:(RNVBuffer *)buffer {
    if (buffer.storageMode == MTLStorageModePrivate || buffer.direct) return;
    if (!_writes) _writes = [NSMapTable strongToStrongObjectsMapTable];
    [_writes setObject:NSNull.null forKey:buffer];
}
- (void)write:(RNVBuffer *)buffer offset:(NSUInteger)offset size:(NSUInteger)size {
    [self write:buffer rows:(RNVWrittenSpan){offset, size, size, 1}];
}
- (void)write:(RNVBuffer *)buffer rows:(RNVWrittenSpan)s {
    if (buffer.storageMode == MTLStorageModePrivate || buffer.direct || !s.width || !s.rows) return;
    // Callers already checked the complete copy including pitch and depth.
    if (!RNVWithin(s.offset, s.width, buffer.length) || s.pitch < s.width ||
        s.rows - 1 > (buffer.length - s.offset - s.width) / s.pitch) {
        [self addObject:buffer];
        return;
    }
    if (!_writes) _writes = [NSMapTable strongToStrongObjectsMapTable];
    id old = [_writes objectForKey:buffer];
    if (old == NSNull.null) return;
    NSMutableData *ranges = old ?: [NSMutableData data];
    if (!old) [_writes setObject:ranges forKey:buffer];
    if (s.rows > 1 && s.pitch - s.width >= RNVPageBytes &&
        s.rows <= RNVMaxSpans && ranges.length / sizeof(s) <= RNVMaxSpans - s.rows) {
        // A handful of rows far apart need no staging or padding transfer.
        for (NSUInteger row = 0; row < s.rows; ++row) {
            RNVWrittenSpan line = {s.offset + row * s.pitch, s.width, s.width, 1};
            [ranges appendBytes:&line length:sizeof(line)];
        }
        return;
    }
    if (s.pitch == s.width) {
        s.width *= s.rows;
        s.rows = 1;
        s.pitch = s.width;
    }
    [ranges appendBytes:&s length:sizeof(s)];
}
- (BOOL)readBack {
    for (RNVBuffer *buffer in _writes) {
        id plan = [_writes objectForKey:buffer];
        if (![buffer readBackWrites:plan == NSNull.null ? nil : plan]) return NO;
    }
    return YES;
}
@end

@interface RNVTexture : RNVResource <MTLTexture> {
    _Atomic uint64_t _resourceID;
    NSHashTable<RNVTexture *> *_heapViews;
    _Atomic bool _viewed; // _heapViews exists
@package
    RNVTexture *_sourceTexture;
    RNVBuffer *_sourceBuffer;
}
@property NSUInteger width, height, depth, arrayLength, mipmapLevelCount, slices, allocatedSize;
@property(strong) RNVTexture *sourceTexture;
@property(strong) RNVBuffer *sourceBuffer;
@property NSUInteger relativeLevel, relativeSlice, linearOffset, linearPitch;
@property MTLTextureSwizzleChannels viewSwizzle;
@property MTLTextureType textureType;
@property BOOL legacy, allowGPUOptimizedContents;
@property MTLPixelFormat pixelFormat;
@property MTLTextureUsage usage;
@end
@implementation RNVTexture
@synthesize allocatedSize = _allocatedSize;
- (BOOL)deferAliasRelease { return YES; }
// The runtime binds this image in the original block and tracks all aliases
// as one heap. Stencil8, shared memory and placement keep the existing policy.
- (BOOL)canAliasImage {
    RNVHeap *heap = self.ownerHeap;
    return heap && heap.type == MTLHeapTypeAutomatic && heap.storageMode == MTLStorageModePrivate &&
           _pixelFormat != MTLPixelFormatStencil8 && _textureType != MTLTextureTypeTextureBuffer;
}
- (BOOL)canReturnReservation { return self.canAliasImage; }
- (BOOL)hasLiveStorage {
    RNVResource *root = (id)self.rootResource;
    return self.handle && root.handle && (root.deferAliasRelease || !root.isAliasable);
}
- (BOOL)canTransferOnCPU {
    RNVResource *root = (id)self.rootResource;
    if ([root isKindOfClass:RNVTexture.class] && [(RNVTexture *)root canAliasImage] && root.isAliasable)
        return NO;
    return self.hasLiveStorage;
}
// An image that keeps its reservation loses its views when it is reused, so
// its binding holds them. The root keeps only weak links to them.
- (void)rememberView:(RNVTexture *)view {
    if (self.canAliasImage) return;
    @synchronized(self.ownerHeap) {
        if (!_heapViews) _heapViews = [NSHashTable weakObjectsHashTable];
        [_heapViews addObject:view];
        atomic_store(&_viewed, true);
    }
}
- (BOOL)pinIn:(NSMutableSet<RNVObject *> *)resources {
    if (!atomic_load(&_viewed)) return [super pinIn:resources];
    @synchronized(self.ownerHeap) {
        if (![super pinIn:resources]) return NO;
        [resources addObjectsFromArray:_heapViews.allObjects];
        return YES;
    }
}
- (void)discardHandle {
    // Release every view ID before the base. Renderer-side parent
    // references hold the allocation until the last derived view retires.
    for (RNVTexture *view in _heapViews.allObjects) [view discardHandle];
    _heapViews = nil;
    [super discardHandle];
}
- (BOOL)containsSlice:(NSUInteger)slice level:(NSUInteger)level {
    return slice < _slices && level < _mipmapLevelCount;
}
- (MTLSize)extentAtLevel:(NSUInteger)level {
    if (level >= _mipmapLevelCount) return MTLSizeMake(0, 0, 0);
    return MTLSizeMake(RNVMipSize(_width, level), RNVMipSize(_height, level), RNVMipSize(_depth, level));
}
- (NSUInteger)parentRelativeLevel { return _relativeLevel; }
- (NSUInteger)parentRelativeSlice { return _relativeSlice; }
- (NSUInteger)bufferOffset { return _linearOffset; }
- (NSUInteger)bufferBytesPerRow { return _linearPitch; }
- (BOOL)isAliasable {
    return _sourceTexture ? _sourceTexture.isAliasable :
           _sourceBuffer ? _sourceBuffer.isAliasable : [super isAliasable];
}
- (id<MTLHeap>)heap {
    return _sourceTexture ? _sourceTexture.heap : _sourceBuffer ? _sourceBuffer.heap : [super heap];
}
- (NSUInteger)heapOffset {
    return _sourceTexture ? _sourceTexture.heapOffset : _sourceBuffer ? _sourceBuffer.heapOffset : [super heapOffset];
}
- (NSUInteger)firstMipmapInTail {
    return 0;
}
- (NSUInteger)tailSizeInBytes {
    return 0;
}
- (MTLTextureCompressionType)compressionType {
    return MTLTextureCompressionTypeLossless;
}
- (MTLResourceID)gpuResourceID {
    @synchronized(self.heap) {
        if (!self.hasLiveStorage) return (MTLResourceID){0};
        MTLResourceID identifier = RNVResourceID(self, &_resourceID);
        RNVResource *root = (id)self.rootResource;
        // The ID reaches the root's storage: its release waits like the view's.
        if (self.firstExport && root.ownerHeap && !root.firstExport) root.firstExport = self.firstExport;
        if (self.firstExport && [root isKindOfClass:RNVBuffer.class] &&
            (!_usage || (_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageShaderAtomic))))
            ((RNVBuffer *)root).indirectTarget = YES;
        return identifier;
    }
}
- (MTLTextureSwizzleChannels)swizzle { return _viewSwizzle; }
- (MTLSharedTextureHandle *)newSharedTextureHandle {
    return nil;
}
- (id<MTLTexture>)remoteStorageTexture {
    return nil;
}
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)device {
    return nil;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format {
    return [self newTextureViewWithPixelFormat:format textureType:_textureType
                                      levels:NSMakeRange(0,_mipmapLevelCount) slices:NSMakeRange(0,_slices)];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format
                                    textureType:(MTLTextureType)type
                                         levels:(NSRange)levels
                                         slices:(NSRange)slices {
    return [self newViewWithFormat:format type:type levels:levels slices:slices channels:NULL];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format
                                    textureType:(MTLTextureType)type
                                         levels:(NSRange)levels
                                         slices:(NSRange)slices
                                        swizzle:(MTLTextureSwizzleChannels)channels {
    return [self newViewWithFormat:format type:type levels:levels slices:slices channels:&channels];
}
- (id<MTLTexture>)newViewWithFormat:(MTLPixelFormat)format
                                type:(MTLTextureType)type
                              levels:(NSRange)levels
                              slices:(NSRange)slices
                            channels:(const MTLTextureSwizzleChannels *)explicitChannels {
    if (format > UINT32_MAX || type > UINT32_MAX || !levels.length || !slices.length ||
        !RNVWithin(levels.location,levels.length,_mipmapLevelCount) ||
        !RNVWithin(slices.location,slices.length,_slices) ||
        (!RNVColor(format) && !RNVIsAspectFormat(format) && !RNVBlockCompressed(format)))
        return RNVFail(NULL,@"Invalid Metal texture view");
    // A volume has one slice at every mip. Its depth is independent of
    // sliceRange. Cubes instead expose all six faces per array element.
    BOOL cube = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
    if ((type == MTLTextureTypeCube && slices.length != 6) ||
        (type == MTLTextureTypeCubeArray && slices.length % 6) ||
        ((type == MTLTextureType3D) != (_textureType == MTLTextureType3D)) ||
        ((type == MTLTextureType1D || type == MTLTextureType2D || type == MTLTextureTypeTextureBuffer) &&
         slices.length != 1))
        return RNVFail(NULL, @"Invalid Metal texture view dimensions");
    // Omitted channels inherit the parent getter. An explicitly supplied
    // identity is still a swizzle and the child must report it as such.
    MTLTextureSwizzleChannels channels = explicitChannels ? *explicitChannels : self.swizzle;
    if (channels.red > MTLTextureSwizzleAlpha || channels.green > MTLTextureSwizzleAlpha ||
        channels.blue > MTLTextureSwizzleAlpha || channels.alpha > MTLTextureSwizzleAlpha)
        return RNVFail(NULL, @"Invalid Metal texture view swizzle");
    uint64_t swizzle = !explicitChannels ? UINT64_MAX :
        (uint64_t)channels.red | ((uint64_t)channels.green << 8) |
        ((uint64_t)channels.blue << 16) | ((uint64_t)channels.alpha << 24);
    RNVTexture *view=[RNVTexture new];
    MTLSize extent=[self extentAtLevel:levels.location];
    view.sourceTexture=self;
    view.relativeLevel=levels.location;
    view.relativeSlice=slices.location;
    view.width=extent.width;
    view.height=extent.height;
    view.depth=extent.depth;
    view.arrayLength=cube ? slices.length/6 : slices.length;
    view.slices=slices.length;
    view.textureType=type;
    view.mipmapLevelCount=levels.length;
    view.pixelFormat=format;
    view.resourceOptions=self.resourceOptions;
    view.usage=_usage;
    view.allowGPUOptimizedContents=_allowGPUOptimizedContents;
    view.viewSwizzle=channels;
    RNVResource *root = (id)self.rootResource;
    // Reuse waits for the view: both are creations of this heap.
    NSLock *creating = root.ownerHeap ? root.ownerHeap->_creating : nil;
    [creating lock];
    const BOOL live = self.hasLiveStorage;
    if (live) view.handle = RNMTextureView(self.handle, format, type, levels.location, levels.length,
                                           slices.location, slices.length, swizzle);
    if (view.handle && root.ownerHeap && [root isKindOfClass:RNVTexture.class])
        [(RNVTexture *)root rememberView:view];
    [creating unlock];
    if (!live) return RNVFail(NULL, @"Reclaimed Metal texture view");
    return view.handle ? view : RNVFail(NULL, nil);
}
- (id<MTLTexture>)newTextureViewWithDescriptor:(MTLTextureViewDescriptor *)d API_AVAILABLE(macos(26.0)) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    if (@available(macOS 27.0, *))
        if (d.minLOD != 0) return nil;
#endif
    return [self newTextureViewWithPixelFormat:d.pixelFormat
                                   textureType:d.textureType
                                        levels:d.levelRange
                                        slices:d.sliceRange
                                       swizzle:d.swizzle];
}
- (NSUInteger)sampleCount {
    return 1;
}
- (BOOL)isFramebufferOnly {
    return _usage == MTLTextureUsageRenderTarget;
}
- (BOOL)isShareable {
    return NO;
}
- (BOOL)isSparse {
    return NO;
}
- (IOSurfaceRef)iosurface {
    return NULL;
}
- (NSUInteger)iosurfacePlane {
    return 0;
}
- (id<MTLBuffer>)buffer { return _sourceBuffer; }
- (id<MTLTexture>)parentTexture { return _sourceTexture; }
- (id<MTLResource>)rootResource {
    if (_sourceTexture) return _sourceTexture.rootResource;
    return _sourceBuffer ? (id<MTLResource>)_sourceBuffer : self;
}
- (BOOL)containsRegion:(MTLRegion)r level:(NSUInteger)level slice:(NSUInteger)slice {
    if (![self containsSlice:slice level:level] || !r.size.depth || !r.size.width || !r.size.height ||
        !RNVWithin(r.origin.z,r.size.depth,RNVMipSize(_depth,level)))
        return NO;
    MTLSize extent = [self extentAtLevel:level];
    if (!RNVWithin(r.origin.x, r.size.width, extent.width) || !RNVWithin(r.origin.y, r.size.height, extent.height))
        return NO;
    if (!RNVBlockCompressed(_pixelFormat)) return YES;
    // Edge blocks cover the remaining texels of the mip, including 1x1 and 2x2 tails.
    return !(r.origin.x % 4) && !(r.origin.y % 4) &&
           (!(r.size.width % 4) || r.origin.x + r.size.width == extent.width) &&
           (!(r.size.height % 4) || r.origin.y + r.size.height == extent.height);
}
- (NSUInteger)requiredBytes:(MTLRegion)r
                      pitch:(NSUInteger)pitch
                      image:(NSUInteger)image
                      level:(NSUInteger)level
                      slice:(NSUInteger)slice {
    if (![self containsRegion:r level:level slice:slice]) return 0;
    size_t row = 0, rows = 0;
    if (!RNMTextureLayout(_pixelFormat, r.size.width, r.size.height, &row, &rows) || !row || !rows || pitch < row ||
        pitch > NSUIntegerMax / rows)
        return 0;
    NSUInteger bytes = pitch * (rows - 1) + row;
    if ((image && image < bytes) || _pixelFormat==MTLPixelFormatDepth32Float_Stencil8 ||
        _pixelFormat==MTLPixelFormatX32_Stencil8) return 0;
    if (r.size.depth == 1) return bytes;
    if (!image || image > (NSUIntegerMax-bytes)/(r.size.depth-1)) return 0;
    return image*(r.size.depth-1)+bytes;
}
// A linear texture over shared memory is that memory: copy its rows. The
// region was checked against the texture, and the view against the buffer.
- (BOOL)copyDirectRegion:(MTLRegion)r pixels:(void *)pixels pitch:(NSUInteger)pitch write:(BOOL)write {
    RNVTexture *linear = self;
    while (linear.sourceTexture) linear = linear.sourceTexture;
    if (!linear.sourceBuffer.direct || RNVBlockCompressed(_pixelFormat)) return NO;
    size_t row = 0, unit = 0, rows = 0;
    uint8_t *bytes = linear.sourceBuffer.contents;
    if (!bytes || !RNMTextureLayout(_pixelFormat, 1, 1, &unit, &rows) ||
        !RNMTextureLayout(_pixelFormat, r.size.width, r.size.height, &row, &rows)) return NO;
    bytes += linear.linearOffset + r.origin.y * linear.linearPitch + r.origin.x * unit;
    for (NSUInteger y = 0; y < rows; ++y) {
        uint8_t *image = bytes + y * linear.linearPitch, *user = (uint8_t *)pixels + y * pitch;
        memcpy(write ? image : user, write ? user : image, row);
    }
    return YES;
}
- (void)replaceRegion:(MTLRegion)r
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixels
          bytesPerRow:(NSUInteger)pitch
        bytesPerImage:(NSUInteger)image {
    if (!pixels || !self.canTransferOnCPU || ![self requiredBytes:r pitch:pitch image:image level:level slice:slice])
        [NSException raise:NSInvalidArgumentException format:@"Invalid Ready Metal texture upload region"];
    if ([self copyDirectRegion:r pixels:(void *)pixels pitch:pitch write:YES]) return;
    RNVBuffer *source=[self.rootResource isKindOfClass:RNVBuffer.class] ? (RNVBuffer *)self.rootResource : nil;
    RNVUpload flush=[source snapshot];
    if (flush && !flush()) [NSException raise:NSInternalInconsistencyException format:@"Linear texture synchronization failed"];
    for (NSUInteger dz=0;dz<r.size.depth;dz++) {
        const NSUInteger plane=_textureType==MTLTextureType3D ? r.origin.z+dz : slice;
        const uint8_t *base=(const uint8_t *)pixels+dz*image;
        BOOL ok=_legacy ? RNMWriteTexture(self.handle,r.origin.x,r.origin.y,r.size.width,r.size.height,base,pitch)
                        : RNMWriteTextureRegion(self.handle,r.origin.x,r.origin.y,r.size.width,r.size.height,
                                                _pixelFormat,plane,level,base,pitch);
        if (!ok) [NSException raise:NSInvalidArgumentException format:@"Ready Metal texture upload rejected"];
    }
    if (source && ![source readBack]) [NSException raise:NSInternalInconsistencyException format:@"Linear texture writeback failed"];
}
- (void)replaceRegion:(MTLRegion)r
          mipmapLevel:(NSUInteger)level
            withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)pitch {
    [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:pitch bytesPerImage:0];
}
- (void)getBytes:(void *)pixels
      bytesPerRow:(NSUInteger)pitch
    bytesPerImage:(NSUInteger)image
       fromRegion:(MTLRegion)r
      mipmapLevel:(NSUInteger)level
            slice:(NSUInteger)slice {
    if (!pixels || !self.canTransferOnCPU || ![self requiredBytes:r pitch:pitch image:image level:level slice:slice])
        [NSException raise:NSInvalidArgumentException format:@"Invalid Ready Metal texture readback region"];
    if ([self copyDirectRegion:r pixels:pixels pitch:pitch write:NO]) return;
    RNVBuffer *source=[self.rootResource isKindOfClass:RNVBuffer.class] ? (RNVBuffer *)self.rootResource : nil;
    RNVUpload flush=[source snapshot];
    if (flush && !flush()) [NSException raise:NSInternalInconsistencyException format:@"Linear texture synchronization failed"];
    for (NSUInteger dz=0;dz<r.size.depth;dz++) {
        const NSUInteger plane=_textureType==MTLTextureType3D ? r.origin.z+dz : slice;
        uint8_t *base=(uint8_t *)pixels+dz*image;
        BOOL ok=_legacy ? RNMReadTexture(self.handle,r.origin.x,r.origin.y,r.size.width,r.size.height,base,pitch)
                        : RNMReadTextureRegion(self.handle,r.origin.x,r.origin.y,r.size.width,r.size.height,
                                                _pixelFormat,plane,level,base,pitch);
        if (!ok) [NSException raise:NSInvalidArgumentException format:@"Ready Metal texture readback rejected"];
    }
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)pitch fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level {
    [self getBytes:bytes bytesPerRow:pitch bytesPerImage:0 fromRegion:r mipmapLevel:level slice:0];
}
@end

static RNVTexture *RNVPrepareTexture(MTLTextureDescriptor *descriptor) {
    MTLTextureDescriptor *d = [descriptor copy];
    const BOOL cube = d.textureType==MTLTextureTypeCube || d.textureType==MTLTextureTypeCubeArray;
    const BOOL volume = d.textureType==MTLTextureType3D;
    const BOOL buffer = d.textureType==MTLTextureTypeTextureBuffer;
    const BOOL line = d.textureType==MTLTextureType1D || d.textureType==MTLTextureType1DArray || buffer;
    const BOOL array = d.textureType==MTLTextureType2DArray || d.textureType==MTLTextureTypeCubeArray ||
                       d.textureType==MTLTextureType1DArray;
    NSUInteger limit=buffer ? (1u<<27) : volume ? 2048 : 16384;
    if ((!cube && !array && !volume && !line && d.textureType!=MTLTextureType2D) || d.sampleCount!=1 ||
        !d.arrayLength || (!array && d.arrayLength!=1) || d.arrayLength>2048/(cube ? 6 : 1) ||
        !d.width || !d.height || !d.depth || d.width>limit || d.height>limit ||
        (volume ? d.depth>2048 : d.depth!=1) || (line && (d.height!=1 || d.mipmapLevelCount!=1)) ||
        (cube && d.width!=d.height))
        return RNVFail(NULL,@"Unsupported Metal texture dimensions, type or sample count");
    const MTLPixelFormat format = d.pixelFormat;
    const BOOL bc = RNVBlockCompressed(format);
    if ((bc && (!RNMSupportsBC() || (d.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)))) ||
        (bc && line) || (!bc && !RNVColor(format) && !RNVIsAspectFormat(format)) ||
        (RNVIsAspectFormat(format) && (d.usage & MTLTextureUsageShaderAtomic)))
        return RNVFail(NULL, @"Unsupported Ready Metal texture format or usage");
    const MTLTextureUsage accepted =
        MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget |
        MTLTextureUsagePixelFormatView | MTLTextureUsageShaderAtomic;
    if (d.storageMode > MTLStorageModePrivate || (d.usage & ~accepted) || !RNVIdentitySwizzle(d.swizzle) ||
        d.compressionType != MTLTextureCompressionTypeLossless)
        return RNVFail(NULL, @"Unsupported Ready Metal texture options");

    NSUInteger maxLevels = 1;
    for (NSUInteger n = MAX(d.depth,MAX(d.width,d.height)); n > 1; n >>= 1)
        maxLevels++;
    if (!d.mipmapLevelCount || d.mipmapLevelCount > maxLevels) return RNVFail(NULL, @"Invalid Metal mip count");
    NSUInteger slices = d.arrayLength * (cube ? 6 : 1), total = 0;
    for (NSUInteger level = 0; level < d.mipmapLevelCount; level++) {
        size_t row = 0, rows = 0;
        if (!RNMTextureLayout(format, RNVMipSize(d.width, level), RNVMipSize(d.height, level), &row, &rows) || !row ||
            !rows || row > ((512ULL << 20) - total) / slices / rows / RNVMipSize(d.depth,level))
            return RNVFail(NULL, @"Ready Metal texture exceeds 512 MiB or has an invalid layout");
        total += row * rows * slices * RNVMipSize(d.depth,level);
    }
    RNVTexture *texture = [RNVTexture new];
    texture.resourceOptions = d.resourceOptions;
    texture.width = d.width;
    texture.height = d.height;
    texture.depth = d.depth;
    texture.viewSwizzle=d.swizzle;
    texture.arrayLength = d.arrayLength;
    texture.mipmapLevelCount = d.mipmapLevelCount;
    texture.slices = slices;
    texture.textureType = d.textureType;
    texture.pixelFormat = format;
    texture.usage = d.usage;
    texture.allocatedSize = total;
    texture.allowGPUOptimizedContents = d.allowGPUOptimizedContents;
    texture.legacy = d.textureType == MTLTextureType2D && d.mipmapLevelCount == 1 && RNVLegacyTextureFormat(format);
    return texture;
}

static RNMHeapTexture RNVHeapDescription(RNVTexture *tex) {
    return (RNMHeapTexture){tex.width,       tex.height,      tex.pixelFormat,      tex.usage,
                            tex.storageMode, tex.textureType, tex.mipmapLevelCount,
                            tex.textureType==MTLTextureType3D ? tex.depth : tex.arrayLength};
}
static id<MTLTexture> RNVLinearView(RNVBuffer *buffer, MTLTextureDescriptor *d,
                                     NSUInteger offset, NSUInteger pitch) {
    if (buffer.isAliasable || !d || d.storageMode!=buffer.storageMode ||
        (d.textureType!=MTLTextureType2D && d.textureType!=MTLTextureTypeTextureBuffer) ||
        d.mipmapLevelCount!=1 || !RNVColor(d.pixelFormat)) return RNVFail(NULL,@"Unsupported buffer texture");
    RNVTexture *view=RNVPrepareTexture(d);
    if (!view) return nil;
    size_t row=0,rows=0;
    if (!RNMTextureLayout(d.pixelFormat,d.width,d.height,&row,&rows) || !row || !rows ||
        offset>buffer.length || row>buffer.length-offset || (rows>1 &&
        (pitch<row || pitch>(buffer.length-offset-row)/(rows-1)))) return RNVFail(NULL,@"Invalid buffer texture range");
    RNMHeapTexture descriptor=RNVHeapDescription(view);
    view.handle=RNMTextureOverBuffer(buffer.handle,offset,pitch,&descriptor);
    if (!view.handle) return RNVFail(NULL,nil);
    // A view exposes another way to reach these bytes. An ordinary
    // buffer declaration alone cannot describe all of its texture uses.
    buffer.hasLinearView = YES;
    view.sourceBuffer=buffer;
    view.linearOffset=offset;
    view.linearPitch=pitch;
    view.allocatedSize=0;
    return view;
}

static BOOL RNVHeapOptions(MTLResourceOptions options) {
    NSUInteger storage = (options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
    NSUInteger cpu = (options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift;
    NSUInteger hazard = (options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift;
    return !(options &
             ~(MTLResourceStorageModeMask | MTLResourceCPUCacheModeMask | MTLResourceHazardTrackingModeMask)) &&
           (storage == MTLStorageModeShared || storage == MTLStorageModePrivate) &&
           cpu <= MTLCPUCacheModeWriteCombined && hazard <= MTLHazardTrackingModeTracked;
}
static MTLSizeAndAlign RNVHeapSizing(RNMHeapInfo info) {
    if (!info.first || !info.second || (info.second & (info.second - 1))) return (MTLSizeAndAlign){0};
    return (MTLSizeAndAlign){.size = info.first, .align = info.second};
}
// A lease holds one pin per staged buffer across overlapping declarations of
// the same heap. It is not a cache of CPU data. Every submission still sees
// late maps, indirect writes, and edits through previously returned pointers.
@interface RNVHeapBuffers : RNVObject {
@public
    NSArray<RNVBuffer *> *_items;
    NSUInteger _users;
    NSArray<RNVBuffer *> *_mappedItems;
    uint64_t _mappingGeneration;
}
- (NSArray<RNVBuffer *> *)mappedItems;
- (void)leave;
@end
@implementation RNVHeapBuffers
- (NSArray<RNVBuffer *> *)mappedItems {
    @synchronized(self) {
        RNVHeap *heap = _items.firstObject.ownerHeap;
        uint64_t generation = atomic_load_explicit(&heap->_cpuMappingGeneration, memory_order_acquire);
        if (!_mappedItems || _mappingGeneration != generation) {
            NSMutableArray<RNVBuffer *> *items = [NSMutableArray new];
            for (RNVBuffer *buffer in _items)
                if (atomic_load_explicit(&buffer->_cpuVisible, memory_order_acquire)) [items addObject:buffer];
            _mappedItems = items;
            _mappingGeneration = generation;
        }
        return _mappedItems;
    }
}
- (void)leave {
    @synchronized(_items.firstObject.ownerHeap) {
        if (--_users == 0)
            for (RNVBuffer *buffer in _items) [buffer unpin];
    }
}
@end

static pthread_mutex_t RNVAliasLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t RNVAliasLeft = PTHREAD_COND_INITIALIZER;
static void RNVAliasHeld(RNVHeap *heap) { atomic_fetch_add(&heap->_aliasesHeld, 1); }
static void RNVAliasGone(RNVHeap *heap) {
    pthread_mutex_lock(&RNVAliasLock);
    atomic_fetch_sub(&heap->_aliasesHeld, 1);
    pthread_cond_broadcast(&RNVAliasLeft);
    pthread_mutex_unlock(&RNVAliasLock);
}
@implementation RNVHeap
- (instancetype)initWithDescriptor:(MTLHeapDescriptor *)descriptor {
    if (!(self = [super init])) return nil;
    MTLHeapDescriptor *d = [descriptor copy];
    if (!d.size || !RNVHeapOptions(d.resourceOptions) ||
        (d.type != MTLHeapTypeAutomatic && d.type != MTLHeapTypePlacement))
        return RNVFail(NULL, @"Ready Metal requires an automatic or placement heap in shared or private storage");
    self.handle = RNMCreateHeap(d.size, d.storageMode, d.type);
    if (!self.handle) return RNVFail(NULL, nil);
    _resourceOptions = d.resourceOptions;
    _type = d.type;
    _size = d.size;
    _members = [NSHashTable weakObjectsHashTable];
    _aliases = [NSHashTable weakObjectsHashTable];
    _creating = [NSLock new];
    if (_type == MTLHeapTypeAutomatic && self.storageMode == MTLStorageModePrivate)
        _extensions = [NSMutableIndexSet new];
    // Before the first placement this is exactly the maximum contiguous
    // span of the renderer's backing blocks, even for a segmented heap.
    RNMHeapInfo empty = {0};
    if (RNMHeapStats(self.handle, 0, &empty) && !empty.first && empty.second <= _size) _span = empty.second;
    atomic_fetch_add_explicit(&RNVResourceBytes, _size, memory_order_relaxed);
    return self;
}
- (void)dealloc {
    atomic_fetch_sub_explicit(&RNVResourceBytes, _size + _extensions.count, memory_order_relaxed);
}
// The size stays what the application asked for, its memory may be more.
- (NSUInteger)size {
    return _size;
}
- (NSUInteger)currentAllocatedSize {
    @synchronized(self) {
        return _size + _extensions.count;
    }
}
- (NSUInteger)allocatedSize {
    return self.currentAllocatedSize;
}
- (MTLStorageMode)storageMode {
    return (_resourceOptions & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
}
- (MTLCPUCacheMode)cpuCacheMode {
    return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift;
}
- (MTLHazardTrackingMode)hazardTrackingMode {
    MTLHazardTrackingMode mode =
        (_resourceOptions & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift;
    return mode == MTLHazardTrackingModeDefault ? MTLHazardTrackingModeUntracked : mode;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    return MTLPurgeableStateNonVolatile;
}
// makeAliasable already holds this heap's lock.
- (void)retireBuffer:(RNVResource *)resource {
    if (![_staged containsObject:resource]) return;
    [_staged removeObject:resource];
    _stagedSnapshot = nil;
}
// Forgets what no outstanding epoch holds back, each time the list has doubled.
- (void)keepRange:(RNVHeapRange)range {
    const uint64_t oldest = atomic_load(&RNVOldestOpen);
    if (oldest > range.until) return;
    @synchronized(self) {
        if (!_released) _released = [NSMutableData data];
        [_released appendBytes:&range length:sizeof range];
        const NSUInteger count = _released.length / sizeof range;
        if (count < _releasedLimit) return;
        RNVHeapRange *ranges = _released.mutableBytes;
        NSUInteger kept = 0;
        for (NSUInteger i = 0; i < count; ++i)
            if (oldest <= ranges[i].until) ranges[kept++] = ranges[i];
        _released.length = kept * sizeof range;
        _releasedLimit = MAX((NSUInteger)64, 2 * kept);
    }
}
- (void)registerAlias:(RNVResource *)resource {
    // The resource owns its heap. No strong heap -> resource edge.
    [_aliases addObject:resource];
}
- (void)forgetAlias:(RNVResource *)resource {
    [_aliases removeObject:resource];
}
- (RNMHeapInfo)physicalStats:(NSUInteger)alignment {
    RNMHeapInfo info = {0};
    if ((alignment && (alignment & (alignment - 1))) || !RNMHeapStats(self.handle, alignment, &info) ||
        // Holes of further blocks are not bounded by what `first` leaves.
        info.first > _size || info.second > (_extensions ? _size : _size - info.first))
        return (RNMHeapInfo){0};
    return info;
}
static int RNVRangeOrder(const void *a, const void *b) {
    const NSUInteger x = ((const RNVHeapRange *)a)->offset, y = ((const RNVHeapRange *)b)->offset;
    return x < y ? -1 : x > y;
}
// Only called for live aliases, with the heap locked. Find free ranges
// without crossing a backing block. An unpinned alias is logically free
// even while it still has a handle. Never count the same bytes twice.
- (RNMHeapInfo)layout:(NSUInteger)align need:(NSUInteger)need first:(NSUInteger *)first
              lendPinned:(BOOL)lendPinned {
    NSArray *members = _members.allObjects;
    const uint64_t oldest = atomic_load(&RNVOldestOpen);
    const RNVHeapRange *released = _released.bytes;
    const NSUInteger pending = _released.length / sizeof(*released);
    RNVHeapRange *taken = malloc((members.count + pending + 1) * sizeof(*taken));
    if (!taken) return (RNMHeapInfo){0};
    NSUInteger count = 0;
    for (RNVResource *resource in members) {
        if (!resource.handle || resource.reservationReturned || resource.reclaimable ||
            (lendPinned && resource.canYield)) continue;
        taken[count++] = (RNVHeapRange){resource.placementOffset, resource.heapAllocation, 0};
    }
    for (NSUInteger i = 0; i < pending; ++i)
        if (oldest <= released[i].until) taken[count++] = released[i];
    qsort(taken, count, sizeof(*taken), RNVRangeOrder);
    __block NSUInteger next = 0, used = 0, largest = 0;
    // The heap's own bytes, then each further block: ascending, like the ranges.
    void (^walk)(NSRange, NSUInteger) = ^(NSRange block, NSUInteger span) {
        NSUInteger cursor = block.location;
        for (;;) {
            const RNVHeapRange *range = next < count && taken[next].offset < NSMaxRange(block) ? &taken[next] : NULL;
            if (range) ++next;
            NSUInteger end = range ? range->offset : NSMaxRange(block);
            while (cursor < end) {
                NSUInteger part = MIN(end - cursor, span - (cursor - block.location) % span);
                NSUInteger padding = (-cursor) & (align - 1);
                if (padding < part) {
                    largest = MAX(largest, part - padding);
                    if (first && *first == UINT64_MAX && need <= part - padding) *first = cursor + padding;
                }
                cursor += part;
            }
            if (!range) return;
            used += range->size;
            cursor = MAX(cursor, end + range->size);
        }
    };
    walk(NSMakeRange(0, _size), _span);
    [_extensions enumerateRangesUsingBlock:^(NSRange block, BOOL *stop) { walk(block, block.length); }];
    free(taken);
    return (RNMHeapInfo){MIN(used, _size), largest};
}
// Outside the common pool nothing else lets go of a retired buffer that a
// declaration was holding: do it before an allocation could take its bytes.
- (BOOL)hasAliases {
    @synchronized(self) {
        if (!_extensions)
            for (RNVResource *resource in _aliases.allObjects) [resource discardRetired];
        return _aliases.anyObject != nil || atomic_load(&_aliasesHeld);
    }
}
// The last reference to an aliasable resource is often a command buffer's, let
// go on a completion thread. From there until its release is posted the bytes
// look free here and are taken in the renderer: an allocation in between would
// be refused, or take a further block it does not need. Waits for those, and
// says whether there was one. Only under pressure, and never for good: past a
// second the renderer decides.
- (BOOL)awaitAliases {
    BOOL waited = NO;
    for (unsigned rounds = 0; rounds < 1000; ++rounds, waited = YES) {
        @autoreleasepool {
            NSUInteger here = 0;
            @synchronized(self) {
                for (RNVResource *resource in _aliases.allObjects)
                    here += resource.holdsAlias;
            }
            pthread_mutex_lock(&RNVAliasLock);
            const NSUInteger held = atomic_load(&_aliasesHeld);
            // The time only covers an object that this very pool kept.
            const struct timespec limit = {.tv_nsec = 1000000};
            if (held > here) pthread_cond_timedwait_relative_np(&RNVAliasLeft, &RNVAliasLock, &limit);
            pthread_mutex_unlock(&RNVAliasLock);
            if (held <= here) break;
        }
    }
    return waited;
}
- (RNMHeapInfo)stats:(NSUInteger)alignment {
    if (alignment && (alignment & (alignment - 1))) return (RNMHeapInfo){0};
    @synchronized(self) {
        if (_span && _aliases.anyObject) return [self layout:MAX(1, alignment) need:0 first:NULL lendPinned:NO];
    }
    return [self physicalStats:alignment];
}
// Prefer an unused interval. Only under pressure, or for an explicit
// placement, retire the minimal intersecting set before asking the renderer.
// The renderer still validates the layout and rejects live overlaps itself.
- (void)prepareReuse:(RNMHeapInfo)fit offset:(NSUInteger)offset {
    if (!_span || !fit.first || !fit.second || (fit.second & (fit.second - 1))) return;
    if (offset == UINT64_MAX && [self physicalStats:fit.second].second >= fit.first) return;
    if ([self awaitAliases] && offset == UINT64_MAX && [self physicalStats:fit.second].second >= fit.first) return;
    [self returnAliases:fit offset:offset];
    // One that was chosen, or passed over, may have begun to go meanwhile.
    [self awaitAliases];
}
- (void)returnAliases:(RNMHeapInfo)fit offset:(NSUInteger)offset {
    NSMutableArray *replace = [NSMutableArray array];
    @synchronized(self) {
        BOOL lendPinned = NO;
        if (offset == UINT64_MAX) {
            [self layout:fit.second need:fit.first first:&offset lendPinned:NO];
            // First prefer free space, then ordinary unpinned aliases, and
            // only then reservations that queued work still uses.
            if (offset == UINT64_MAX) {
                lendPinned = YES;
                [self layout:fit.second need:fit.first first:&offset lendPinned:YES];
            }
        }
        // Without a window the renderer may still take a further block.
        if (offset == UINT64_MAX || offset % fit.second ||
            (_type == MTLHeapTypePlacement && !RNVWithin(offset, fit.first, _size))) return;
        for (RNVResource *r in _members.allObjects) {
            if (!r.handle || r.reservationReturned || r.placementOffset >= offset + fit.first ||
                r.placementOffset + r.heapAllocation <= offset) continue;
            if (!(r.reclaimable || (lendPinned && r.canYield))) return;
            [replace addObject:r];
        }
        // A command that completes meanwhile must not release what is being
        // returned.
        for (RNVResource *r in replace)
            if (r.canReturnReservation) r->_returning = YES;
    }
    BOOL refused = NO;
    for (RNVResource *r in replace) {
        if (!r.canReturnReservation) continue;
        // Do not turn a failed handoff into the destruction of the old
        // object. The renderer remains authoritative for the next fit.
        // The wire operation takes buffers as well as images.
        const BOOL returned = !refused && RNMHeapAliasTexture(self.handle, r.handle);
        refused = !returned;
        @synchronized(self) {
            r->_returning = NO;
            if (returned) {
                r.reservationReturned = YES;
                RNVAliasGone(self);
            }
            [r discardRetired];
            if (returned) [_aliases removeObject:r];
        }
    }
    if (refused) return;
    @synchronized(self) {
        // A texture may have been bound while the lock was free.
        for (RNVResource *r in replace) {
            if (r.canReturnReservation || !r.reclaimable) continue;
            [r discardHandle];
            [_aliases removeObject:r];
        }
    }
}
- (NSUInteger)usedSize {
    return [self stats:0].first;
}
// What an allocation can get now, a further block included: an application
// that asks first would otherwise never reach it.
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    RNMHeapInfo room = {0};
    if (!_extensions || (alignment && (alignment & (alignment - 1))) ||
        !RNMHeapRoom(self.handle, alignment, &room) || room.second > _size)
        return [self stats:alignment].second;
    // Aliasable reservations are free too, and only counted here.
    return self.hasAliases ? MAX(room.second, [self stats:alignment].second) : room.second;
}
// Snapshot only the already-addressable buffers. A member created or
// exported after this declaration must still get conservative readback. Only
// a staged buffer is ever read back.
- (void)visitAddressedBuffers:(void (^)(RNVBuffer *))visit {
    if (self.storageMode == MTLStorageModePrivate || !atomic_load_explicit(&_generation, memory_order_acquire) ||
        !atomic_load_explicit(&RNVAddressedBuffers, memory_order_relaxed)) return;
    @synchronized(self) {
        for (RNVBuffer *buffer in _staged.allObjects)
            if (buffer.indirectTarget) visit(buffer);
    }
}
- (NSUInteger)pinStagedIn:(NSMutableSet<RNVObject *> *)resources after:(NSUInteger)generation {
    @synchronized(self) {
        if (generation == _generation) return generation;
        if (_staged.count < 32) {
            for (RNVResource *buffer in _staged.allObjects) [buffer pinIn:resources];
        } else {
            RNVHeapBuffers *group = _stagedSnapshot;
            if (!group || !group->_users) {
                NSMutableSet *pinned = [NSMutableSet setWithCapacity:_staged.count];
                for (RNVResource *buffer in _staged.allObjects) [buffer pinIn:pinned];
                if (!pinned.count) return _generation;
                group = [RNVHeapBuffers new];
                group->_items = pinned.allObjects;
                _stagedSnapshot = group;
            }
            if (![resources containsObject:group]) {
                [resources addObject:group];
                group->_users++;
            }
        }
        return _generation;
    }
}
- (BOOL)accepts:(MTLResourceOptions)options offset:(NSUInteger)offset {
    if (!RNVHeapOptions(options)) return NO;
    if ((_type == MTLHeapTypeAutomatic) != (offset == UINT64_MAX)) return NO;
    if (offset != UINT64_MAX && offset >= _size) return NO;
    if ((options ^ _resourceOptions) & MTLResourceStorageModeMask) return NO;
    if (self.storageMode != MTLStorageModePrivate && ((options ^ _resourceOptions) & MTLResourceCPUCacheModeMask))
        return NO;
    return (options & MTLResourceHazardTrackingModeMask) != MTLResourceHazardTrackingModeTracked ||
           self.hazardTrackingMode == MTLHazardTrackingModeTracked;
}
- (BOOL)adopt:(RNVResource *)object offset:(NSUInteger)offset allocation:(RNMHeapInfo)info {
    const BOOL further = info.first >= RNVHeapExtension;
    const NSRange block = further ? RNVExtensionBlock(info.first) : NSMakeRange(0, _size);
    if (!object.handle || !info.second || (further && !_extensions) ||
        !RNVWithin(info.first - block.location, info.second, block.length) ||
        (offset != UINT64_MAX && offset != info.first))
        return NO;
    object.placementOffset = info.first;
    object.heapAllocation = info.second;
    object.ownerHeap = self;
    @synchronized(self) {
        [_members addObject:object];
        if (further && ![_extensions containsIndex:block.location]) {
            [_extensions addIndexesInRange:block];
            atomic_fetch_add_explicit(&RNVResourceBytes, block.length, memory_order_relaxed);
        }
        if ([object isKindOfClass:RNVBuffer.class] && ((RNVBuffer *)object)->_staged) {
            if (!_staged) _staged = [NSHashTable weakObjectsHashTable];
            [_staged addObject:object];
            _stagedSnapshot = nil;
            _generation++;
        }
    }
    return YES;
}
- (id<MTLBuffer>)allocateBuffer:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    if (!length || length > self.device.maxBufferLength || ![self accepts:options offset:offset])
        return RNVFail(NULL, @"Invalid Ready Metal heap buffer options or placement");
    RNVBuffer *buffer = [RNVBuffer new];
    buffer.resourceOptions = options;
    buffer.length = length;
    RNMHeapInfo info = {0}, fit;
    [_creating lock];
    if (self.hasAliases && RNMHeapBufferSize(length, options, &fit)) [self prepareReuse:fit offset:offset];
    buffer.handle = RNMHeapBuffer(self.handle, offset, length, options, &info);
    buffer.deviceInitialized = YES;
    [buffer adoptSharedMemory];
    const BOOL adopted = info.second >= length && [self adopt:buffer offset:offset allocation:info];
    [_creating unlock];
    return adopted ? buffer : RNVFail(NULL, nil);
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [self allocateBuffer:length options:options offset:UINT64_MAX];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    if (offset == UINT64_MAX) return RNVFail(NULL, @"Invalid placement heap offset");
    return [self allocateBuffer:length options:options offset:offset];
}
- (id<MTLTexture>)allocateTexture:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset {
    RNVTexture *texture = RNVPrepareTexture(descriptor);
    if (!texture) return nil;
    if (![self accepts:texture.resourceOptions offset:offset])
        return RNVFail(NULL, @"Invalid Ready Metal heap texture options or placement");
    RNMHeapTexture wire = RNVHeapDescription(texture);
    RNMHeapInfo info = {0}, fit;
    [_creating lock];
    if (self.hasAliases && RNMHeapTextureSize(&wire, &fit)) [self prepareReuse:fit offset:offset];
    texture.handle = RNMHeapNewTexture(self.handle, offset, &wire, &info);
    texture.allocatedSize = info.second;
    const BOOL adopted = [self adopt:texture offset:offset allocation:info];
    [_creating unlock];
    return adopted ? texture : RNVFail(NULL, nil);
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    return [self allocateTexture:descriptor offset:UINT64_MAX];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset {
    if (offset == UINT64_MAX) return RNVFail(NULL, @"Invalid placement heap offset");
    return [self allocateTexture:descriptor offset:offset];
}
@end

BOOL RNMEncodeDrawable(id<MTLTexture> texture, const void **bytes, size_t *size) {
    if (!RNMPyrowave() || ![texture isKindOfClass:RNVTexture.class] || texture.device != RNMHostedDevice() ||
        texture.pixelFormat != MTLPixelFormatBGRA8Unorm)
        return NO;
    return RNMEncodedFrame(((RNVTexture *)texture).handle, texture.width, texture.height, bytes, size);
}

BOOL RNMDisplayDrawable(id<MTLTexture> texture) {
    if (!RNMExternalDisplay() || ![texture isKindOfClass:RNVTexture.class] || texture.device != RNMHostedDevice() ||
        texture.pixelFormat != MTLPixelFormatBGRA8Unorm)
        return NO;
    return RNMPresentTexture(((RNVTexture *)texture).handle, texture.width, texture.height);
}

BOOL RNMReadDrawable(id<MTLTexture> texture, void *base, size_t pitch) {
    if (!base || ![texture isKindOfClass:RNVTexture.class] || texture.device != RNMHostedDevice() ||
        (texture.pixelFormat != MTLPixelFormatBGRA8Unorm && texture.pixelFormat != MTLPixelFormatBGRA8Unorm_sRGB))
        return NO;
    return RNMReadTexture(((RNVTexture *)texture).handle, 0, 0, texture.width, texture.height, base, pitch);
}

@interface RNVSampler : RNVObject <MTLSamplerState> {
    _Atomic uint64_t _resourceID;
}
@property RNMSampler settings;
@end
@implementation RNVSampler
- (MTLResourceID)gpuResourceID {
    // A direct-only sampler stays bindable through set*SamplerState:.
    // Its descriptor did not request export into argument-buffer bytes.
    if (!self.settings.argumentBuffers) return (MTLResourceID){0};
    return RNVResourceID(self, &_resourceID);
}
@end

static RNVSampler *RNVCreateSampler(RNMSampler settings, NSString *label) {
    RNVSampler *state = [RNVSampler new];
    state.settings = settings;
    state.label = label;
    state.handle = RNMCreateSampler(&settings);
    if (!state.handle) return nil;
    if (settings.argumentBuffers) {
        // Creation must fail before returning an unaddressable sampler.
        MTLResourceID identifier = state.gpuResourceID;
        uint64_t value;
        memcpy(&value, &identifier, sizeof value);
        if (!value) return nil;
    }
    return state;
}

@interface RNVRenderPipeline : RNVObject <MTLRenderPipelineState> {
@package
    uint64_t _writeMasks;
}
@property uint64_t writeMasks;
@property(strong) RNVFunction *vertex, *fragment;
@end
@implementation RNVRenderPipeline
- (NSUInteger)maxTotalThreadsPerThreadgroup {
    return 0;
}
- (BOOL)supportIndirectCommandBuffers {
    return NO;
}
@end
@interface RNVComputePipeline : RNVObject <MTLComputePipelineState> {
@package
    uint32_t _writeMask;
}
@property(strong) RNVFunction *kernel;
@property NSUInteger maxTotalThreadsPerThreadgroup, threadExecutionWidth;
@property uint32_t writeMask;
@end
@implementation RNVComputePipeline
- (NSUInteger)staticThreadgroupMemoryLength {
    return RNMThreadgroupMemoryLength(self.handle);
}
- (BOOL)supportIndirectCommandBuffers {
    return NO;
}
@end
static BOOL RNVDepthFormat(MTLPixelFormat format) {
    return format == MTLPixelFormatDepth16Unorm || format == MTLPixelFormatDepth32Float ||
           format == MTLPixelFormatDepth32Float_Stencil8;
}
static BOOL RNVStencilFormat(MTLPixelFormat format) {
    return format == MTLPixelFormatStencil8 || format == MTLPixelFormatDepth32Float_Stencil8;
}
static BOOL RNVEncodeStencil(MTLStencilDescriptor *face, uint64_t *args) {
    if (!face) {
        args[0] = MTLCompareFunctionAlways;
        args[2] = args[3] = UINT32_MAX;
        return YES;
    }
    if (face.stencilCompareFunction > MTLCompareFunctionAlways ||
        face.stencilFailureOperation > MTLStencilOperationDecrementWrap ||
        face.depthFailureOperation > MTLStencilOperationDecrementWrap ||
        face.depthStencilPassOperation > MTLStencilOperationDecrementWrap) return NO;
    args[0] = face.stencilCompareFunction;
    args[1] = face.stencilFailureOperation | (face.depthFailureOperation << 8) |
              (face.depthStencilPassOperation << 16);
    args[2] = face.readMask;
    args[3] = face.writeMask;
    return YES;
}
@interface RNVDepthState : RNVObject <MTLDepthStencilState> {
@package
    RNMCommand _command;
}
@property RNMCommand command;
@end
@implementation RNVDepthState
@end

// A fence is a session object retained until its last submission retires.
@interface RNVFence : RNVObject <MTLFence>
@end
@implementation RNVFence
@end

// Timeline values belong to this session only. `value` is what the CPU sees:
// it rises after GPU completion. `posted` rises in an asynchronous session once
// the work before a signal is posted, which already orders later GPU work.
// Waiting for the next value never holds the transport lock.
@interface RNVEventNotification : NSObject
@property uint64_t value;
@property BOOL gpu; // a GPU wait: posted work satisfies it too
@property(strong) dispatch_queue_t queue;
@property(copy) void (^handler)(id, uint64_t);
@end
@implementation RNVEventNotification
@end

@interface RNVEvent : NSObject <MTLEvent> {
    NSCondition *_condition;
    uint64_t _value, _posted;
    NSMutableArray<RNVEventNotification *> *_notifications;
}
@property(copy) NSString *label;
- (uint64_t)currentValue;
- (void)raiseTo:(uint64_t)value;
- (void)post:(uint64_t)value;
- (BOOL)reached:(uint64_t)value;
- (void)subscribe:(RNVEventNotification *)notification;
- (void)remove:(RNVEventNotification *)notification;
@end

@implementation RNVEvent
- (instancetype)init {
    if ((self = [super init])) {
        _condition = [NSCondition new];
        _notifications = [NSMutableArray new];
    }
    return self;
}
- (id<MTLDevice>)device {
    return RNMHostedDevice();
}
- (uint64_t)currentValue {
    [_condition lock];
    uint64_t value = _value;
    [_condition unlock];
    return value;
}
- (void)deliver:(RNVEventNotification *)notice {
    uint64_t value = _value;
    dispatch_async(notice.queue, ^{
        notice.handler(self, value);
    });
}
// Caller holds the condition.
- (uint64_t)valueFor:(RNVEventNotification *)notice {
    return notice.gpu ? MAX(_value, _posted) : _value;
}
- (void)deliverReached {
    if (!_notifications.count) return;
    NSMutableArray *pending = [NSMutableArray new];
    for (RNVEventNotification *notice in _notifications) {
        if (notice.value <= [self valueFor:notice])
            [self deliver:notice];
        else
            [pending addObject:notice];
    }
    _notifications = pending;
}
- (BOOL)reached:(uint64_t)value {
    [_condition lock];
    BOOL reached = MAX(_value, _posted) >= value;
    [_condition unlock];
    return reached;
}
- (void)post:(uint64_t)value {
    [_condition lock];
    if (value > _posted) {
        _posted = value;
        [self deliverReached];
    }
    [_condition unlock];
}
- (void)subscribe:(RNVEventNotification *)notice {
    [_condition lock];
    if ([self valueFor:notice] >= notice.value)
        [self deliver:notice];
    else
        [_notifications addObject:notice];
    [_condition unlock];
}
- (void)remove:(RNVEventNotification *)notice {
    [_condition lock];
    [_notifications removeObjectIdenticalTo:notice];
    [_condition unlock];
}
- (void)raiseTo:(uint64_t)value {
    [_condition lock];
    if (value > _value) {
        _value = value;
        [self deliverReached];
        [_condition broadcast];
    }
    [_condition unlock];
}
@end

@interface RNVSharedEvent : RNVEvent <MTLSharedEvent>
@end
@implementation RNVSharedEvent
- (id<MTLDevice>)device {
    return nil; // MTLEvent.device is nil for a shared event.
}
- (uint64_t)signaledValue {
    return self.currentValue;
}
- (void)setSignaledValue:(uint64_t)value {
    if (RNMConnected()) [self raiseTo:value];
}
- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block {
    if (!listener || !block) return;
    RNVEventNotification *notice = [RNVEventNotification new];
    notice.value = value;
    notice.queue = listener.dispatchQueue;
    notice.handler = block;
    [self subscribe:notice];
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
    CFTimeInterval end = CACurrentMediaTime() + (double)milliseconds / 1000.;
    [_condition lock];
    while (_value < value && RNMConnected()) {
        double remaining = end - CACurrentMediaTime();
        if (remaining <= 0) break;
        // A closed channel must also release a long CPU wait.
        [_condition waitUntilDate:[NSDate dateWithTimeIntervalSinceNow:MIN(remaining, 0.1)]];
    }
    BOOL reached = _value >= value;
    [_condition unlock];
    return reached;
}
- (MTLSharedEventHandle *)newSharedEventHandle {
    return RNVFail(NULL, @"Ready shared events are local to the current process");
}
@end

// Records end at a closed encoder. Keeping each blob alongside its records
// preserves inline byte offsets even when an event splits a command buffer.
@interface RNVEventBoundary : NSObject
@property(strong) RNVEvent *event;
@property uint64_t value;
@property BOOL signal;
@property(strong) NSData *records, *blob;
@property(strong) RNVOutputs *outputs;
@end
@implementation RNVEventBoundary
@end

// A snapshot advances the CPU dirty-range shadow. An encoder behind an
// event wait must not advance that shadow before an earlier reader resumes.
// Track only buffers crossing such a boundary (and their queued users).
static NSCountedSet *RNVDelayedBuffers(void) {
    static NSCountedSet *buffers;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ buffers = [NSCountedSet new]; });
    return buffers;
}
static _Atomic NSUInteger RNVDeferredCommands;

@class RNVCommands;
// Work of an asynchronous session that waits for a serial, in posting order.
@interface RNVStep : NSObject {
@public
    uint64_t _serial;
    dispatch_block_t _block;
}
@end
@implementation RNVStep
@end
@interface RNVQueue : RNVObject <MTLCommandQueue> {
@package
    // Readbacks and shared event values never share a thread with the
    // application's handlers, which may wait for either.
    dispatch_queue_t _signals, _completions;
    uint64_t _lastSerial;               // submission queue only
    NSMutableArray<RNVStep *> *_steps;  // under RNVProgressLock
}
@property(strong) dispatch_semaphore_t slots;
@property(strong) dispatch_group_t tail;
- (dispatch_group_t)reserve:(dispatch_group_t)completion;
@end

// One event of the renderer per serial. Nothing here blocks: the reader thread
// takes this lock, so it is never held across a call that can wait.
@interface RNVResult : NSObject
@property uint64_t gpuNS, received;
@property CFTimeInterval time;
@property(strong) NSString *failure;
@end
@implementation RNVResult
@end
static NSLock *RNVProgressLock;
static uint64_t RNVCompletedSerial;
static NSMutableDictionary<NSNumber *, RNVResult *> *RNVResults;
static NSMutableSet<RNVQueue *> *RNVWaitingQueues;
static _Atomic bool RNVRendererLost;

static void RNVDispatchReached(RNVQueue *queue) {
    while (queue->_steps.count && queue->_steps[0]->_serial <= RNVCompletedSerial) {
        dispatch_async(queue->_signals, queue->_steps[0]->_block);
        [queue->_steps removeObjectAtIndex:0];
    }
    if (!queue->_steps.count) [RNVWaitingQueues removeObject:queue];
}
// Runs block on the queue's signal thread once serial has completed, behind
// everything registered before it. Zero and past serials are already there.
static void RNVAfterSerial(RNVQueue *queue, uint64_t serial, dispatch_block_t block) {
    RNVStep *step = [RNVStep new];
    step->_serial = serial;
    step->_block = block;
    [RNVProgressLock lock];
    [queue->_steps addObject:step];
    [RNVWaitingQueues addObject:queue];
    RNVDispatchReached(queue);
    [RNVProgressLock unlock];
}
static RNVResult *RNVTakeResult(uint64_t serial) {
    [RNVProgressLock lock];
    RNVResult *result = RNVResults[@(serial)];
    [RNVResults removeObjectForKey:@(serial)];
    [RNVProgressLock unlock];
    return result;
}

// A present ticket: its drawable and its packet arrive from different threads.
@interface RNVPacket : NSObject {
@public
    id<RNMHostedDrawable> _drawable;
    RNVCommands *_command;
    uint32_t _mode;
    CFTimeInterval _time;
    uint64_t _posted, _arrived, _gpuNS;
    void *_bytes;
    size_t _length;
    NSString *_failure;
    BOOL _received;
}
@end
@implementation RNVPacket
@end
static NSMutableDictionary<NSNumber *, RNVPacket *> *RNVPackets; // under RNVProgressLock
static void RNVDeliver(RNVPacket *packet);
static RNVPacket *RNVPacketFor(uint64_t ticket) {
    RNVPacket *packet = RNVPackets[@(ticket)];
    if (!packet) RNVPackets[@(ticket)] = packet = [RNVPacket new];
    return packet;
}
// Caller holds the lock. Tickets are posted and received in order, and a
// ticket is registered before the next one is posted: delivery keeps order.
static void RNVDeliverIfComplete(uint64_t ticket) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create(
            "app.ready.native-metal.packets",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    });
    RNVPacket *packet = RNVPackets[@(ticket)];
    if (!packet->_command || !packet->_received) return;
    [RNVPackets removeObjectForKey:@(ticket)];
    dispatch_async(queue, ^{
        @autoreleasepool {
            RNVDeliver(packet);
        }
    });
}
static void RNVSerialCompleted(void *context, uint64_t serial, const char *error, uint64_t gpuNS) {
    @autoreleasepool {
        RNVResult *result = [RNVResult new];
        result.gpuNS = gpuNS;
        result.received = RNPNow();
        result.time = CACurrentMediaTime();
        if (error) result.failure = [NSString stringWithUTF8String:error] ?: @"Ready external renderer failed";
        [RNVProgressLock lock];
        RNVResults[@(serial)] = result;
        RNVCompletedSerial = MAX(RNVCompletedSerial, serial);
        for (RNVQueue *queue in RNVWaitingQueues.allObjects) RNVDispatchReached(queue);
        [RNVProgressLock unlock];
    }
}
static void RNVPacketReceived(void *context, uint64_t ticket, void *bytes, size_t length, uint64_t gpuNS,
                              const char *error) {
    @autoreleasepool {
        uint64_t arrived = RNPNow();
        NSString *failure = error ? [NSString stringWithUTF8String:error] ?: @"pyrowave-encode-failed" : nil;
        [RNVProgressLock lock];
        RNVPacket *packet = RNVPacketFor(ticket);
        packet->_bytes = bytes;
        packet->_length = length;
        packet->_gpuNS = gpuNS;
        packet->_arrived = arrived;
        packet->_failure = failure;
        packet->_received = YES;
        RNVDeliverIfComplete(ticket);
        [RNVProgressLock unlock];
    }
}
// Outstanding work was failed already. Release whatever still waits, so that
// no handler, group or semaphore stays behind.
static void RNVRendererClosed(void *context) {
    @autoreleasepool {
        [RNVProgressLock lock];
        atomic_store(&RNVRendererLost, true);
        RNVCompletedSerial = UINT64_MAX;
        for (RNVQueue *queue in RNVWaitingQueues.allObjects) RNVDispatchReached(queue);
        [RNVProgressLock unlock];
    }
}
static void RNVInstallEvents(void) {
    static const RNMEvents events = {RNVSerialCompleted, RNVPacketReceived, RNVRendererClosed, RNVTwinUnshared,
                                     RNVTwinWritten};
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        RNVProgressLock = [NSLock new];
        RNVResults = [NSMutableDictionary new];
        RNVWaitingQueues = [NSMutableSet new];
        RNVPackets = [NSMutableDictionary new];
        RNMSetEvents(&events, NULL);
    });
}
// Offsets into the inline data move with it when two streams become one.
static void RNVRebase(RNMCommand *record, NSUInteger base) {
    if (record->op == RNMBytes) record->args[1] += base;
    else if (record->op == RNMBarrierResources || record->op == RNMViewports || record->op == RNMScissors)
        record->args[0] += base;
}

@interface RNVParallelBudget : NSObject {
  @public
    _Atomic NSUInteger remaining;
}
- (BOOL)reserve:(NSUInteger)size;
@end
@implementation RNVParallelBudget
- (BOOL)reserve:(NSUInteger)size {
    NSUInteger room = atomic_load_explicit(&remaining, memory_order_relaxed);
    while (size <= room) {
        if (atomic_compare_exchange_weak_explicit(&remaining, &room, room - size,
                                                  memory_order_relaxed, memory_order_relaxed)) return YES;
    }
    return NO;
}
@end

enum { RNVCommandByteLimit = 64u << 20 }; // RNMSubmit: records plus blob
@interface RNVCommands : RNVObject <MTLCommandBuffer> {
@package // the encoders and the other streams record through these
    dispatch_group_t _predecessor, _submissionGroup;
    RNVCommitEpoch *_epoch;
    NSMutableArray<RNVEventBoundary *> *_events;
    RNVEventNotification *_waiting;
    NSArray<RNVUpload> *_uploads;
    // Aggregate wire payload across all event segments. Records and inline
    // data are charged before allocation, even on parallel child streams.
    NSUInteger _nextStep, _encodedBytes;
    BOOL _hasWait, _deferred, _presentationAttempted, _submissionReleased;
    uint64_t _committedAt, _parkedAt, _profileCommand;
    uint64_t _commitCPU, _postCPU;      // Row 96, only while profiling.
    CFTimeInterval _lastGPUReceipt;
    RNVEvent *_waitEvent;
    uint64_t _waitValue;
    // Asynchronous session. The records not yet posted, joined across events
    // that need no split, and the plain signals that follow them.
    BOOL _async, _runOwned, _joined, _tail, _posting, _recapture, _collectAgain;
    NSData *_run, *_runBlob;
    RNVOutputs *_runOutputs;
    NSMutableArray<RNVEventBoundary *> *_runSignals;
    RNVEventBoundary *_announce;
    // Signal thread of the queue, then whoever the dispatch chain hands to.
    uint64_t _ownSerial, _receivedAt;
    NSError *_executionError;
    NSError *_error;
    MTLCommandBufferStatus _status;
    BOOL _encoding;
    RNVParallelBudget *_budget; // parallel child streams only
    // The open records, then what commit or an event boundary made of them.
    RNVStreamBytes _recordBuffer, _blobBuffer;
    // Objects retainObject: admitted since the outputs of this segment were
    // made, and the generation at which each declared heap's staged members
    // were last pinned.
    RNVMap _seen, _heapUses;
    dispatch_group_t _timed; // held until the GPU time of a presented frame is known
    BOOL _missingGPUTime;
    uint64_t _gpuNanoseconds;
}
@property(strong) RNVQueue *commandQueue;
@property MTLCommandBufferStatus status;
@property(strong) NSError *error;
@property CFTimeInterval GPUStartTime, GPUEndTime;
@property(strong) NSData *records, *blob;
@property(nonatomic,strong) NSMutableSet<RNVObject *> *resources;
- (void)declareHeapUse:(RNVHeap *)heap;
@property(nonatomic,strong) RNVOutputs *outputs;
@property(strong) NSMutableArray<MTLCommandBufferHandler> *scheduled, *completed;
@property(strong) dispatch_group_t scheduleGroup, completionGroup;
@property(strong) id<RNMHostedDrawable> target;
@property uint32_t presentMode;
@property CFTimeInterval presentTime;
@property(nonatomic) BOOL encoding;
@property(nonatomic,strong) RNVParallelBudget *budget;
- (NSUInteger)remainingCommandBytes;
- (BOOL)reserveCommandBytes:(NSUInteger)bytes;
- (void)append:(RNMCommand)record;
- (uint64_t)retainObject:(id)object type:(Class)type;
- (void)reject:(NSString *)why;
- (void)finishFlightWithReceipt:(BOOL)ok duration:(uint64_t)ns;
- (instancetype)initWithQueue:(RNVQueue *)queue;
@end

// These are local recording failures. A guest may ignore its NSError, so
// report each class once, without recording labels, commands or shader data.
typedef NS_ENUM(unsigned, RNVRecordingError) {
    RNVRecordAfterCommit,
    RNVRecordWithoutEncoder,
    RNVRecordLimit,
    RNVParallelRecordLimit,
    RNVParallelHeaderLimit,
    RNVInvalidHeaderBudget,
};
static BOOL RNVRejectRecording(RNVCommands *owner, RNVRecordingError reason) {
    static NSString *const messages[] = {
        [RNVRecordAfterCommit] = @"Metal command recorded after commit",
        [RNVRecordWithoutEncoder] = @"Metal command recorded without an active encoder",
        [RNVRecordLimit] = @"Metal command records and inline data exceed 64 MiB",
        [RNVParallelRecordLimit] = @"Parallel Metal commands exceed the 64 MiB payload limit",
        [RNVParallelHeaderLimit] = @"Parallel Metal pass headers exceed the 64 MiB payload limit",
        [RNVInvalidHeaderBudget] = @"Invalid parallel Metal header accounting",
    };
    static dispatch_once_t reports[sizeof messages / sizeof messages[0]];
    dispatch_once(&reports[reason], ^{ NSLog(@"Ready Metal: %@", messages[reason]); });
    [owner reject:messages[reason]];
    return NO;
}

// The handle, if the object may still be bound: what retainObject: checked when
// it first admitted it, which makeAliasable or a discard can end later.
static inline uint64_t RNVLiveHandle(__unsafe_unretained RNVObject *object, Class type) {
    const uint64_t handle = atomic_load_explicit(&object->_handle, memory_order_relaxed);
    if (!handle) return 0;
    if (type == RNVBuffer.class)
        return atomic_load_explicit(&((RNVResource *)object)->_aliasable, memory_order_acquire) ? 0 : handle;
    if (type != RNVTexture.class) return handle;
    __unsafe_unretained RNVTexture *image = (RNVTexture *)object;
    if (!image->_sourceTexture && !image->_sourceBuffer) return handle;
    while (image->_sourceTexture) image = image->_sourceTexture;
    __unsafe_unretained RNVBuffer *bytes = image->_sourceBuffer;
    if (bytes)
        return atomic_load_explicit(&bytes->_handle, memory_order_relaxed) &&
               !atomic_load_explicit(&bytes->_aliasable, memory_order_acquire) ? handle : 0;
    return atomic_load_explicit(&image->_handle, memory_order_relaxed) ? handle : 0;
}
// An object enters a command buffer once. Repeats take no lock and write no
// memory that another thread's encoder reads.
static inline uint64_t RNVRetain(__unsafe_unretained RNVCommands *stream, __unsafe_unretained id object,
                                 Class type) {
    if (!stream) return 0;
    if (object_getClass(object) == type && RNVMapFind(&stream->_seen, (__bridge const void *)object)) {
        const uint64_t handle = RNVLiveHandle(object, type);
        if (handle) return handle;
    }
    return [stream retainObject:object type:type];
}
// The common case of reserveCommandBytes:, which reports every refusal.
static inline BOOL RNVCharge(__unsafe_unretained RNVCommands *stream, NSUInteger bytes) {
    if (__builtin_expect(stream->_error || stream->_budget || stream->_status >= MTLCommandBufferStatusCommitted ||
                         !stream->_encoding || bytes > RNVCommandByteLimit - stream->_encodedBytes, 0))
        return [stream reserveCommandBytes:bytes];
    stream->_encodedBytes += bytes;
    return YES;
}
static inline BOOL RNVEmit(__unsafe_unretained RNVCommands *stream, const RNMCommand *record) {
    if (!stream || !RNVCharge(stream, sizeof *record)) return NO;
    memcpy(RNVExtend(&stream->_recordBuffer, sizeof *record), record, sizeof *record);
    return YES;
}

// Encoder state that Metal keeps until it is set again. Setting the value it
// already has changes nothing, so no record is sent for it.
typedef NS_ENUM(unsigned, RNVState) {
    RNVStatePipeline,
    RNVStateDepth,
    RNVStateStencil,
    RNVStateCull,
    RNVStateWinding,
    RNVStateFill,
    RNVStateBias,
    RNVStateClip,
    RNVStateBlend,
    RNVStateViewport,
    RNVStateScissor,
    RNVStateCount,
};
enum { RNVStageCount = 3, RNVBufferSlots = 31, RNVTextureSlots = 128, RNVSamplerSlots = 16 };
typedef struct { uint64_t handle, offset, stride; } RNVSentBuffer;

@interface RNVEncoder : RNVObject <MTLRenderCommandEncoder, MTLComputeCommandEncoder, MTLBlitCommandEncoder> {
    NSMutableSet<RNVBuffer *> *_indirectReads;
    NSMapTable<RNVBuffer *, NSNumber *> *_readStages;
    BOOL _sawIndirectWrite;
    // Bound buffers, which the command buffer keeps alive. _unmarked are those
    // not yet entered in the outputs as written by a shader.
    __unsafe_unretained RNVBuffer *_buffers[RNVStageCount][RNVBufferSlots];
    uint32_t _bound[RNVStageCount], _unmarked[RNVStageCount];
    // What the renderer was last told, valid where the matching bit is set.
    RNVSentBuffer _sentBuffers[RNVStageCount][RNVBufferSlots];
    uint64_t _sentTextures[RNVStageCount][RNVTextureSlots];
    uint64_t _sentSamplers[RNVStageCount][RNVSamplerSlots];
    uint32_t _buffersSent[RNVStageCount], _samplersSent[RNVStageCount], _statesSent;
    uint64_t _texturesSent[RNVStageCount][RNVTextureSlots / 64];
    RNMCommand _states[RNVStateCount];
}
@property(nonatomic,strong) RNVCommands *owner;
@property(nonatomic) uint32_t encoderKind;
@property(nonatomic,weak) RNVBuffer *visibilityBuffer;
@property(nonatomic) uint64_t writeMasks;
@end

@implementation RNVEncoder
- (void)pushDebugGroup:(NSString *)group {
}
- (void)popDebugGroup {
}
- (void)insertDebugSignpost:(NSString *)string {
}
- (void)endEncoding {
    RNVEmit(_owner, &(RNMCommand){.op = RNMEndEncoding});
    _owner.encoding = NO;
    _owner = nil;
    _indirectReads = nil;
    _readStages = nil;
}
// Records state that replaces the value last sent, if it differs.
- (void)setState:(RNVState)state record:(const RNMCommand *)record {
    if ((_statesSent & (1u << state)) && !memcmp(&_states[state], record, sizeof *record)) return;
    if (!RNVEmit(_owner, record)) return;
    _states[state] = *record;
    _statesSent |= 1u << state;
}
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp {
    if (_encoderKind != RNMBeginRender || !isfinite(bias) || !isfinite(slope) || !isfinite(clamp)) {
        [_owner reject:@"Invalid Metal depth bias"];
        return;
    }
    [self setState:RNVStateBias
            record:&(RNMCommand){RNMDepthBias, 0, {RNVFloat(bias), RNVFloat(slope), RNVFloat(clamp)}}];
}
- (void)setDepthClipMode:(MTLDepthClipMode)mode {
    if (_encoderKind != RNMBeginRender || mode > MTLDepthClipModeClamp) {
        [_owner reject:@"Invalid Metal depth clip mode"];
        return;
    }
    [self setState:RNVStateClip record:&(RNMCommand){RNMDepthClip, 0, {mode}}];
}
- (void)storeAction:(MTLStoreAction)action forAttachment:(NSUInteger)slot {
    if (_encoderKind != RNMBeginRender || slot >= 10 || action > MTLStoreActionStore) {
        [_owner reject:@"Invalid final Metal store action"];
        return;
    }
    if (_owner.budget) {
        [_owner reject:@"Only the parallel parent can set store actions"];
        return;
    }
    [_owner append:(RNMCommand){RNMStore, 0, {slot, action}}];
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index {
    [self storeAction:action forAttachment:index < 8 ? index : NSUIntegerMax];
}
- (void)setDepthStoreAction:(MTLStoreAction)action {
    [self storeAction:action forAttachment:8];
}
- (void)setStencilStoreAction:(MTLStoreAction)action {
    [self storeAction:action forAttachment:9];
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    if (_encoderKind != RNMBeginRender || mode > MTLVisibilityResultModeCounting ||
        (mode != MTLVisibilityResultModeDisabled && (offset % 8 || !RNVWithin(offset, 8, self.visibilityBuffer.length)))) {
        [_owner reject:@"Invalid Metal visibility result range"];
        return;
    }
    if (mode != MTLVisibilityResultModeDisabled)
        [_owner.outputs write:self.visibilityBuffer offset:offset size:8];
    [_owner append:(RNMCommand){RNMVisibility, 0, {mode, offset}}];
}
- (void)encodeFence:(id<MTLFence>)fence operation:(uint32_t)operation stages:(MTLRenderStages)stages {
    BOOL render = _encoderKind == RNMBeginRender && stages &&
                  !(stages & ~(MTLRenderStageVertex | MTLRenderStageFragment));
    BOOL other = !stages && (_encoderKind == RNMBeginCompute || _encoderKind == RNMBeginBlit);
    if (!render && !other) {
        [_owner reject:@"Invalid Metal fence stages"];
        return;
    }
    uint64_t handle = [_owner retainObject:fence type:RNVFence.class];
    if (handle) [_owner append:(RNMCommand){operation, 0, {handle, stages}}];
}
- (void)updateFence:(id<MTLFence>)fence {
    [self encodeFence:fence operation:RNMUpdateFence stages:0];
}
- (void)waitForFence:(id<MTLFence>)fence {
    [self encodeFence:fence operation:RNMWaitForFence stages:0];
}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    [self encodeFence:fence operation:RNMUpdateFence stages:stages];
}
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    [self encodeFence:fence operation:RNMWaitForFence stages:stages];
}
- (MTLRenderStages)defaultUsageStages {
    return _encoderKind == RNMBeginRender ? MTLRenderStageVertex | MTLRenderStageFragment : 0;
}
- (void)declareIndirectRead:(__unsafe_unretained RNVBuffer *)buffer stages:(MTLRenderStages)stages {
    if (_sawIndirectWrite || !buffer.indirectTarget || buffer.direct || buffer.hasLinearView || buffer.isAliasable ||
        buffer.storageMode == MTLStorageModePrivate) return;
    // The translator reports unbound stores for a render pipeline as a
    // whole. A single-stage declaration is not sufficient evidence.
    const MTLRenderStages both = MTLRenderStageVertex | MTLRenderStageFragment;
    if (_encoderKind == RNMBeginRender && stages != both) {
        if (!_readStages) _readStages = [NSMapTable strongToStrongObjectsMapTable];
        stages |= [_readStages objectForKey:buffer].unsignedIntegerValue;
        [_readStages setObject:@(stages) forKey:buffer];
        if (stages != both) return;
    }
    if (!_indirectReads) _indirectReads = [NSMutableSet new];
    [_indirectReads addObject:buffer];
}
- (void)useResource:(__unsafe_unretained id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    [self useResource:resource usage:usage stages:self.defaultUsageStages];
}
- (void)useResource:(__unsafe_unretained id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    const MTLResourceUsage known = MTLResourceUsageRead | MTLResourceUsageWrite | MTLResourceUsageSample;
    BOOL compute = _encoderKind == RNMBeginCompute && stages == 0;
    BOOL render =
        _encoderKind == RNMBeginRender && stages && !(stages & ~(MTLRenderStageVertex | MTLRenderStageFragment));
    if ((!compute && !render) || !usage || (usage & ~known)) {
        [_owner reject:@"Invalid indirect Metal resource usage or stages"];
        return;
    }
    BOOL buffer = object_getClass(resource) == RNVBuffer.class;
    uint64_t handle = RNVRetain(_owner, resource, buffer ? RNVBuffer.class : RNVTexture.class);
    if (!handle) return;
    // Keep indirect resources through submission, including the CPU writes
    // preceding commit and the shared-buffer readback following completion.
    if (buffer) {
        RNVNeedsTwin((RNVBuffer *)resource);
        if (usage & MTLResourceUsageWrite) [_owner.outputs addObject:(id)resource];
        else [self declareIndirectRead:(RNVBuffer *)resource stages:stages];
    }
    RNVEmit(_owner, &(RNMCommand){RNMUseResource, buffer ? 0u : 1u, {handle, usage, stages}});
}
- (void)useResources:(id<MTLResource> __unsafe_unretained const *)items
               count:(NSUInteger)n
               usage:(MTLResourceUsage)usage {
    [self useResources:items count:n usage:usage stages:self.defaultUsageStages];
}
- (void)useResources:(id<MTLResource> __unsafe_unretained const *)items
               count:(NSUInteger)n
               usage:(MTLResourceUsage)usage
              stages:(MTLRenderStages)stages {
    if ((n && !items) || n > 65536) {
        [_owner reject:@"Invalid indirect Metal resource list"];
        return;
    }
    for (NSUInteger i = 0; i < n; i++) {
        [self useResource:items[i] usage:usage stages:stages];
        if (_owner && _owner->_error) return;
    }
}
- (void)useHeap:(__unsafe_unretained id<MTLHeap>)heap {
    [self useHeap:heap stages:self.defaultUsageStages];
}
- (void)useHeap:(__unsafe_unretained id<MTLHeap>)heap stages:(MTLRenderStages)stages {
    BOOL compute = _encoderKind == RNMBeginCompute && stages == 0;
    BOOL render =
        _encoderKind == RNMBeginRender && stages && !(stages & ~(MTLRenderStageVertex | MTLRenderStageFragment));
    if (!compute && !render) {
        [_owner reject:@"Invalid indirect Metal heap stages"];
        return;
    }
    uint64_t handle = RNVRetain(_owner, heap, RNVHeap.class);
    if (!handle) return;
    // A heap declaration covers indirect reads. Writes are declared with
    // useResource:usage:, which also arranges CPU readback for mapped bytes.
    if (!_sawIndirectWrite && atomic_load_explicit(&RNVAddressedBuffers, memory_order_relaxed)) {
        [(RNVHeap *)heap visitAddressedBuffers:^(RNVBuffer *buffer) {
            [self declareIndirectRead:buffer stages:stages];
        }];
    }
    // Declaring a heap this command buffer already pinned, unchanged since,
    // needs neither its lock nor another pass over its members.
    const RNVMapSlot *used = RNVMapFind(&_owner->_heapUses, (__bridge const void *)heap);
    if (!used || used->value != atomic_load_explicit(&((RNVHeap *)heap)->_generation, memory_order_acquire))
        [_owner declareHeapUse:(RNVHeap *)heap];
    RNVEmit(_owner, &(RNMCommand){RNMUseHeap, 0, {handle, stages}});
}
- (void)useHeaps:(id<MTLHeap> __unsafe_unretained const *)items count:(NSUInteger)n {
    [self useHeaps:items count:n stages:self.defaultUsageStages];
}
- (void)useHeaps:(id<MTLHeap> __unsafe_unretained const *)items count:(NSUInteger)n stages:(MTLRenderStages)stages {
    if ((n && !items) || n > 65536) {
        [_owner reject:@"Invalid Metal heap list"];
        return;
    }
    for (NSUInteger i = 0; i < n; i++) {
        [self useHeap:items[i] stages:stages];
        if (_owner && _owner->_error) return;
    }
}
- (void)setRenderPipelineState:(__unsafe_unretained id<MTLRenderPipelineState>)p {
    uint64_t handle = RNVRetain(_owner, p, RNVRenderPipeline.class);
    _writeMasks = handle ? ((RNVRenderPipeline *)p)->_writeMasks : UINT64_MAX;
    [self setState:RNVStatePipeline record:&(RNMCommand){RNMPipeline, 0, {handle}}];
}
- (void)setComputePipelineState:(__unsafe_unretained id<MTLComputePipelineState>)p {
    uint64_t handle = RNVRetain(_owner, p, RNVComputePipeline.class);
    _writeMasks = handle ? ((RNVComputePipeline *)p)->_writeMask : UINT32_MAX;
    [self setState:RNVStatePipeline record:&(RNMCommand){RNMPipeline, 0, {handle}}];
}
- (void)setDepthStencilState:(__unsafe_unretained id<MTLDepthStencilState>)state {
    if (state && object_getClass(state) != RNVDepthState.class) {
        [_owner reject:@"Invalid depth state"];
        return;
    }
    if (state) {
        [self setState:RNVStateDepth record:&((RNVDepthState *)state)->_command];
        return;
    }
    [self setState:RNVStateDepth record:&(RNMCommand){RNMSetDepthState, 0, {MTLCompareFunctionAlways, 0}}];
}
- (void)setStencilReferenceValue:(uint32_t)value {
    [self setStencilFrontReferenceValue:value backReferenceValue:value];
}
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back {
    [self setState:RNVStateStencil record:&(RNMCommand){RNMStencilReference, 0, {front, back}}];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_encoderKind != RNMBeginCompute || index >= 31 || length > self.device.maxThreadgroupMemoryLength) {
        [_owner reject:@"Invalid Metal threadgroup memory allocation"];
        return;
    }
    [_owner append:(RNMCommand){RNMThreadgroupMemory, 0, {length, index}}];
}
- (BOOL)validBarrierAfter:(MTLRenderStages)after before:(MTLRenderStages)before {
    const MTLRenderStages both = MTLRenderStageVertex | MTLRenderStageFragment;
    if (_encoderKind == RNMBeginCompute) return !after && !before;
    return _encoderKind == RNMBeginRender && after && before && !((before | after) & ~both);
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    [self memoryBarrierWithScope:scope afterStages:0 beforeStages:0];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope
                  afterStages:(MTLRenderStages)after
                 beforeStages:(MTLRenderStages)before {
    MTLBarrierScope allowed = MTLBarrierScopeBuffers | MTLBarrierScopeTextures;
    if (_encoderKind == RNMBeginRender) allowed |= MTLBarrierScopeRenderTargets;
    if (!scope || (scope & ~allowed) || ![self validBarrierAfter:after before:before]) {
        [_owner reject:@"Invalid Metal barrier scope or stages"];
        return;
    }
    [_owner append:(RNMCommand){RNMBarrierScope, 0, {scope, after, before}}];
}
- (void)memoryBarrierWithResources:(id<MTLResource> __unsafe_unretained const *)items count:(NSUInteger)n {
    [self memoryBarrierWithResources:items count:n afterStages:0 beforeStages:0];
}
- (void)memoryBarrierWithResources:(id<MTLResource> __unsafe_unretained const *)items
                            count:(NSUInteger)n
                      afterStages:(MTLRenderStages)after
                     beforeStages:(MTLRenderStages)before {
    const NSUInteger start = _owner ? _owner->_blobBuffer.length : 0;
    if (!items || !n || n > 65536 || ![self validBarrierAfter:after before:before]) {
        [_owner reject:@"Invalid Metal resource barrier"];
        return;
    }
    if (![_owner reserveCommandBytes:n * sizeof(uint64_t)]) return;
    // Serialize only session-local object numbers. Keep the pointed-to
    // resources, including views and heap ranges, live through completion.
    for (NSUInteger i = 0; i < n; i++) {
        Class type = [items[i] isKindOfClass:RNVBuffer.class] ? RNVBuffer.class : RNVTexture.class;
        uint64_t handle = RNVRetain(_owner, items[i], type);
        if (!handle) return;
        memcpy(RNVExtend(&_owner->_blobBuffer, sizeof handle), &handle, sizeof handle);
    }
    [_owner append:(RNMCommand){RNMBarrierResources, 0, {start, n, after, before}}];
}
- (void)textureBarrier {
    if (_encoderKind != RNMBeginRender) {
        [_owner reject:@"Metal texture barrier outside a render pass"];
        return;
    }
    [_owner append:(RNMCommand){.op = RNMTextureBarrier}];
}
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)n {
    _Static_assert(sizeof(MTLViewport) == 6 * sizeof(double), "Metal viewport wire layout");
    const NSUInteger start = _owner ? _owner->_blobBuffer.length : 0;
    if (!viewports || !n || n > 16 || _encoderKind != RNMBeginRender) {
        [_owner reject:@"Invalid Metal viewport array"];
        return;
    }
    if (![_owner reserveCommandBytes:n * sizeof(*viewports)]) return;
    memcpy(RNVExtend(&_owner->_blobBuffer, n * sizeof(*viewports)), viewports, n * sizeof(*viewports));
    _statesSent &= ~(1u << RNVStateViewport);
    [_owner append:(RNMCommand){RNMViewports, 0, {start, n}}];
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)n {
    _Static_assert(sizeof(MTLScissorRect) == 4 * sizeof(uint64_t), "Metal scissor wire layout");
    const NSUInteger start = _owner ? _owner->_blobBuffer.length : 0;
    if (!rects || !n || n > 16 || _encoderKind != RNMBeginRender) {
        [_owner reject:@"Invalid Metal scissor array"];
        return;
    }
    if (![_owner reserveCommandBytes:n * sizeof(*rects)]) return;
    memcpy(RNVExtend(&_owner->_blobBuffer, n * sizeof(*rects)), rects, n * sizeof(*rects));
    _statesSent &= ~(1u << RNVStateScissor);
    [_owner append:(RNMCommand){RNMScissors, 0, {start, n}}];
}
- (void)setViewport:(MTLViewport)v {
    [self setState:RNVStateViewport
            record:&(RNMCommand){RNMViewport,
                                 0,
                                 {RNVFloat(v.originX), RNVFloat(v.originY), RNVFloat(v.width), RNVFloat(v.height),
                                  RNVFloat(v.znear), RNVFloat(v.zfar)}}];
}
- (void)setScissorRect:(MTLScissorRect)rect {
    [self setState:RNVStateScissor record:&(RNMCommand){RNMScissor, 0, {rect.x, rect.y, rect.width, rect.height}}];
}
- (void)setCullMode:(MTLCullMode)mode {
    [self setState:RNVStateCull record:&(RNMCommand){RNMSetCullMode, 0, {mode}}];
}
- (void)setFrontFacingWinding:(MTLWinding)w {
    [self setState:RNVStateWinding record:&(RNMCommand){RNMSetWinding, 0, {w}}];
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode {
    [self setState:RNVStateFill record:&(RNMCommand){RNMSetFillMode, 0, {mode}}];
}
- (void)bindBuffer:(__unsafe_unretained id<MTLBuffer>)b offset:(NSUInteger)offset index:(NSUInteger)i stage:(uint32_t)stage {
    [self bindBuffer:b offset:offset index:i stage:stage stride:0];
}
- (void)bindBuffer:(__unsafe_unretained id<MTLBuffer>)b offset:(NSUInteger)offset index:(NSUInteger)i stage:(uint32_t)stage stride:(NSUInteger)stride {
    __unsafe_unretained RNVCommands *stream = _owner;
    if (!stream) return;
    __unsafe_unretained RNVBuffer *buffer = (RNVBuffer *)b;
    if (i >= RNVBufferSlots || (b && (object_getClass(b) != RNVBuffer.class || offset >= buffer->_length))) {
        [stream reject:@"Invalid Ready Metal buffer binding"];
        return;
    }
    const uint64_t handle = b ? RNVRetain(stream, b, RNVBuffer.class) : 0;
    const uint32_t bit = 1u << i;
    __unsafe_unretained RNVBuffer *held = handle ? buffer : nil;
    if (_buffers[stage][i] != held) {
        // Offsets alone never reach here: the flag is tested once per new binding.
        if (held) RNVNeedsTwin(held);
        _buffers[stage][i] = held;
        _bound[stage] = held ? _bound[stage] | bit : _bound[stage] & ~bit;
        _unmarked[stage] |= bit;
    }
    if (b && !handle) return;
    RNVSentBuffer *sent = &_sentBuffers[stage][i];
    if ((_buffersSent[stage] & bit) && sent->handle == handle && sent->offset == offset && sent->stride == stride)
        return;
    if (!RNVEmit(stream, &(RNMCommand){RNMBuffer, stage, {i, handle, offset, stride}})) return;
    *sent = (RNVSentBuffer){handle, offset, stride};
    _buffersSent[stage] |= bit;
}
- (void)changeOffset:(NSUInteger)offset at:(NSUInteger)i stage:(uint32_t)stage {
    [self changeOffset:offset at:i stage:stage stride:0];
}
- (void)changeOffset:(NSUInteger)offset at:(NSUInteger)i stage:(uint32_t)stage stride:(NSUInteger)stride {
    // Past commit the table may name released buffers.
    if (!_owner || _owner->_status >= MTLCommandBufferStatusCommitted) return;
    __unsafe_unretained RNVBuffer *buffer = i < RNVBufferSlots ? _buffers[stage][i] : nil;
    if (!buffer) {
        [_owner reject:@"Missing buffer for offset"];
        return;
    }
    [self bindBuffer:buffer offset:offset index:i stage:stage stride:stride];
}
- (void)bindBytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)i stage:(uint32_t)stage {
    [self bindBytes:bytes length:length index:i stage:stage stride:0];
}
- (void)bindBytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)i stage:(uint32_t)stage stride:(NSUInteger)stride {
    __unsafe_unretained RNVCommands *stream = _owner;
    if (!bytes || !length || length > 4096 || i >= RNVBufferSlots) {
        [stream reject:@"Invalid inline Metal bytes"];
        return;
    }
    _buffers[stage][i] = nil;
    _bound[stage] &= ~(1u << i);
    _buffersSent[stage] &= ~(1u << i);
    if (!stream || !RNVCharge(stream, length)) return;
    const NSUInteger offset = stream->_blobBuffer.length;
    memcpy(RNVExtend(&stream->_blobBuffer, length), bytes, length);
    RNVEmit(stream, &(RNMCommand){RNMBytes, stage, {i, offset, length, stride}});
}
- (void)bindSampler:(__unsafe_unretained id<MTLSamplerState>)sampler
              index:(NSUInteger)i
              stage:(uint32_t)stage
                min:(const float *)minimum
                max:(const float *)maximum {
    if (i >= 16 || (sampler && ![sampler isKindOfClass:RNVSampler.class])) {
        [_owner reject:@"Invalid Ready Metal sampler binding"];
        return;
    }
    __unsafe_unretained RNVSampler *state = (id)sampler;
    __attribute__((objc_precise_lifetime)) RNVSampler *variant = nil;
    if (state && minimum && maximum) {
        if (!isfinite(*minimum) || !isfinite(*maximum) || *minimum < 0 || *minimum > *maximum) {
            [_owner reject:@"Invalid Ready Metal sampler LOD range"];
            return;
        }
        // LOD overrides apply to this binding only. Never mutate the shared sampler.
        RNMSampler options = state.settings;
        if (options.lodMinBits != RNVFloat(*minimum) || options.lodMaxBits != RNVFloat(*maximum)) {
            options.lodMinBits = RNVFloat(*minimum);
            options.lodMaxBits = RNVFloat(*maximum);
            // The variant is only a direct binding. Its ID is never exported.
            options.argumentBuffers = 0;
            variant = RNVCreateSampler(options, state.label);
            if (!variant) {
                [_owner reject:nil];
                return;
            }
            state = variant;
        }
    }
    const uint64_t handle = state ? RNVRetain(_owner, state, RNVSampler.class) : 0;
    const uint32_t bit = 1u << i;
    if ((state && !handle) || ((_samplersSent[stage] & bit) && _sentSamplers[stage][i] == handle)) return;
    if (!RNVEmit(_owner, &(RNMCommand){RNMSamplerState, stage, {i, handle}})) return;
    _sentSamplers[stage][i] = handle;
    _samplersSent[stage] |= bit;
}
- (void)bindSamplers:(id<MTLSamplerState> __unsafe_unretained const *)samplers
                 min:(const float *)lo
                 max:(const float *)hi
               range:(NSRange)range
               stage:(uint32_t)stage {
    if (!samplers || (!!lo != !!hi) || !RNVWithin(range.location, range.length, 16)) {
        [_owner reject:@"Invalid Ready Metal sampler array"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; i++)
        [self bindSampler:samplers[i]
                    index:range.location + i
                    stage:stage
                      min:lo ? lo + i : NULL
                      max:hi ? hi + i : NULL];
}
- (void)setSamplerState:(__unsafe_unretained id<MTLSamplerState>)state atIndex:(NSUInteger)i {
    [self bindSampler:state index:i stage:RNMComputeStage min:NULL max:NULL];
}
- (void)setSamplerState:(__unsafe_unretained id<MTLSamplerState>)state lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i {
    [self bindSampler:state index:i stage:RNMComputeStage min:&lo max:&hi];
}
- (void)setSamplerStates:(id<MTLSamplerState> __unsafe_unretained const *)states withRange:(NSRange)range {
    [self bindSamplers:states min:NULL max:NULL range:range stage:RNMComputeStage];
}
- (void)setSamplerStates:(id<MTLSamplerState> __unsafe_unretained const *)states
            lodMinClamps:(const float *)lo
            lodMaxClamps:(const float *)hi
               withRange:(NSRange)range {
    [self bindSamplers:states min:lo max:hi range:range stage:RNMComputeStage];
}
- (void)setVertexSamplerState:(__unsafe_unretained id<MTLSamplerState>)state atIndex:(NSUInteger)i {
    [self bindSampler:state index:i stage:RNMVertexStage min:NULL max:NULL];
}
- (void)setVertexSamplerState:(__unsafe_unretained id<MTLSamplerState>)state
                  lodMinClamp:(float)lo
                  lodMaxClamp:(float)hi
                      atIndex:(NSUInteger)i {
    [self bindSampler:state index:i stage:RNMVertexStage min:&lo max:&hi];
}
- (void)setVertexSamplerStates:(id<MTLSamplerState> __unsafe_unretained const *)states withRange:(NSRange)range {
    [self bindSamplers:states min:NULL max:NULL range:range stage:RNMVertexStage];
}
- (void)setVertexSamplerStates:(id<MTLSamplerState> __unsafe_unretained const *)states
                  lodMinClamps:(const float *)lo
                  lodMaxClamps:(const float *)hi
                     withRange:(NSRange)range {
    [self bindSamplers:states min:lo max:hi range:range stage:RNMVertexStage];
}
- (void)setFragmentSamplerState:(__unsafe_unretained id<MTLSamplerState>)state atIndex:(NSUInteger)i {
    [self bindSampler:state index:i stage:RNMFragmentStage min:NULL max:NULL];
}
- (void)setFragmentSamplerState:(__unsafe_unretained id<MTLSamplerState>)state
                    lodMinClamp:(float)lo
                    lodMaxClamp:(float)hi
                        atIndex:(NSUInteger)i {
    [self bindSampler:state index:i stage:RNMFragmentStage min:&lo max:&hi];
}
- (void)setFragmentSamplerStates:(id<MTLSamplerState> __unsafe_unretained const *)states withRange:(NSRange)range {
    [self bindSamplers:states min:NULL max:NULL range:range stage:RNMFragmentStage];
}
- (void)setFragmentSamplerStates:(id<MTLSamplerState> __unsafe_unretained const *)states
                    lodMinClamps:(const float *)lo
                    lodMaxClamps:(const float *)hi
                       withRange:(NSRange)range {
    [self bindSamplers:states min:lo max:hi range:range stage:RNMFragmentStage];
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    [self setState:RNVStateBlend
            record:&(RNMCommand){RNMSetBlendColor, 0, {RNVFloat(r), RNVFloat(g), RNVFloat(b), RNVFloat(a)}}];
}
- (void)bindTexture:(__unsafe_unretained id<MTLTexture>)texture index:(NSUInteger)i stage:(uint32_t)stage {
    // Match the array form. Usage zero allows implicit usage. Actual
    // read/write requirements depend on the specialized shader, and one
    // resource can legally occupy multiple indices in the same dispatch.
    if (i >= RNVTextureSlots) {
        [_owner reject:@"Invalid Ready Metal texture binding index"];
        return;
    }
    const uint64_t h = texture ? RNVRetain(_owner, texture, RNVTexture.class) : 0;
    const uint64_t bit = UINT64_C(1) << (i % 64);
    if ((texture && !h) || ((_texturesSent[stage][i / 64] & bit) && _sentTextures[stage][i] == h)) return;
    if (!RNVEmit(_owner, &(RNMCommand){RNMTexture, stage, {i, h}})) return;
    _sentTextures[stage][i] = h;
    _texturesSent[stage][i / 64] |= bit;
}
- (void)bindBuffers:(id<MTLBuffer> __unsafe_unretained const *)buffers
            offsets:(const NSUInteger *)offsets
              range:(NSRange)range
              stage:(uint32_t)stage {
    if (!buffers || !offsets || !RNVWithin(range.location, range.length, 31)) {
        [_owner reject:@"Invalid Metal buffer array"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; i++)
        [self bindBuffer:buffers[i] offset:offsets[i] index:range.location + i stage:stage];
}
- (void)setBuffers:(id<MTLBuffer> __unsafe_unretained const *)buffers
           offsets:(const NSUInteger *)offsets
         withRange:(NSRange)range {
    [self bindBuffers:buffers offsets:offsets range:range stage:RNMComputeStage];
}
- (void)setVertexBuffers:(id<MTLBuffer> __unsafe_unretained const *)buffers
                 offsets:(const NSUInteger *)offsets
               withRange:(NSRange)range {
    [self bindBuffers:buffers offsets:offsets range:range stage:RNMVertexStage];
}
- (void)setFragmentBuffers:(id<MTLBuffer> __unsafe_unretained const *)buffers
                   offsets:(const NSUInteger *)offsets
                 withRange:(NSRange)range {
    [self bindBuffers:buffers offsets:offsets range:range stage:RNMFragmentStage];
}
- (void)bindTextures:(id<MTLTexture> __unsafe_unretained const *)textures range:(NSRange)range stage:(uint32_t)stage {
    if (!textures || !RNVWithin(range.location, range.length, 128)) {
        [_owner reject:@"Invalid Metal texture array"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; i++)
        [self bindTexture:textures[i] index:range.location + i stage:stage];
}
- (void)setTextures:(id<MTLTexture> __unsafe_unretained const *)textures withRange:(NSRange)range {
    [self bindTextures:textures range:range stage:RNMComputeStage];
}
- (void)setVertexTextures:(id<MTLTexture> __unsafe_unretained const *)textures withRange:(NSRange)range {
    [self bindTextures:textures range:range stage:RNMVertexStage];
}
- (void)setFragmentTextures:(id<MTLTexture> __unsafe_unretained const *)textures withRange:(NSRange)range {
    [self bindTextures:textures range:range stage:RNMFragmentStage];
}
- (void)setBuffer:(__unsafe_unretained id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self bindBuffer:b offset:o index:i stage:RNMComputeStage];
}
- (void)setVertexBuffer:(__unsafe_unretained id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self bindBuffer:b offset:o index:i stage:RNMVertexStage];
}
- (void)setFragmentBuffer:(__unsafe_unretained id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self bindBuffer:b offset:o index:i stage:RNMFragmentStage];
}
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self changeOffset:o at:i stage:RNMComputeStage];
}
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self changeOffset:o at:i stage:RNMVertexStage];
}
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self changeOffset:o at:i stage:RNMFragmentStage];
}
- (void)setBytes:(const void *)b length:(NSUInteger)n atIndex:(NSUInteger)i {
    [self bindBytes:b length:n index:i stage:RNMComputeStage];
}
- (void)setVertexBytes:(const void *)b length:(NSUInteger)n atIndex:(NSUInteger)i {
    [self bindBytes:b length:n index:i stage:RNMVertexStage];
}
- (void)setFragmentBytes:(const void *)b length:(NSUInteger)n atIndex:(NSUInteger)i {
    [self bindBytes:b length:n index:i stage:RNMFragmentStage];
}

- (void)setBuffer:(__unsafe_unretained id<MTLBuffer>)buffer offset:(NSUInteger)offset
           attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    [self bindBuffer:buffer offset:offset index:i stage:RNMComputeStage stride:stride];
}
- (void)setBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    [self changeOffset:offset at:i stage:RNMComputeStage stride:stride];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length
          attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    [self bindBytes:bytes length:length index:i stage:RNMComputeStage stride:stride];
}
- (void)setBuffers:(id<MTLBuffer> __unsafe_unretained const *)buffers
                   offsets:(const NSUInteger *)offsets
          attributeStrides:(const NSUInteger *)strides
                 withRange:(NSRange)range {
    if (!buffers || !offsets || !strides || !RNVWithin(range.location, range.length, 31)) {
        [_owner reject:@"Invalid Metal buffer and stride array"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self bindBuffer:buffers[i] offset:offsets[i] index:range.location + i stage:RNMComputeStage stride:strides[i]];
}

- (void)setVertexBuffer:(__unsafe_unretained id<MTLBuffer>)buffer offset:(NSUInteger)offset
           attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    [self bindBuffer:buffer offset:offset index:i stage:RNMVertexStage stride:stride];
}
- (void)setVertexBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    [self changeOffset:offset at:i stage:RNMVertexStage stride:stride];
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length
          attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    [self bindBytes:bytes length:length index:i stage:RNMVertexStage stride:stride];
}
- (void)setVertexBuffers:(id<MTLBuffer> __unsafe_unretained const *)buffers
                   offsets:(const NSUInteger *)offsets
          attributeStrides:(const NSUInteger *)strides
                 withRange:(NSRange)range {
    if (!buffers || !offsets || !strides || !RNVWithin(range.location, range.length, 31)) {
        [_owner reject:@"Invalid Metal buffer and stride array"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self bindBuffer:buffers[i] offset:offsets[i] index:range.location + i stage:RNMVertexStage stride:strides[i]];
}
- (void)setTexture:(__unsafe_unretained id<MTLTexture>)t atIndex:(NSUInteger)i {
    [self bindTexture:t index:i stage:RNMComputeStage];
}
- (void)setVertexTexture:(__unsafe_unretained id<MTLTexture>)t atIndex:(NSUInteger)i {
    [self bindTexture:t index:i stage:RNMVertexStage];
}
- (void)setFragmentTexture:(__unsafe_unretained id<MTLTexture>)t atIndex:(NSUInteger)i {
    [self bindTexture:t index:i stage:RNMFragmentStage];
}
// Inspect the pipeline and bindings at each draw/dispatch. Compute and vertex
// slots are bits 0..30 of the mask, fragment slots bits 32..62.
- (void)markShaderWrites {
    const uint64_t masks = _writeMasks;
    if (!masks || !_owner || _owner->_status >= MTLCommandBufferStatusCommitted) return;
    if (!_sawIndirectWrite && (masks & ((UINT64_C(1) << 63) | (UINT64_C(1) << 31)))) {
        // Declarations accumulate. The first possible indirect write is
        // the cutoff: later reads cannot retroactively qualify earlier work.
        _sawIndirectWrite = YES;
        [_owner.outputs indirectWritesExcept:_indirectReads];
        _indirectReads = nil;
        _readStages = nil;
    }
    if (!(masks & UINT64_C(0x7fffffff7fffffff))) return;
    for (unsigned stage = 0; stage < RNVStageCount; ++stage) {
        uint32_t slots = _bound[stage] & _unmarked[stage] &
                         (uint32_t)(stage == RNMFragmentStage ? masks >> 32 : masks);
        // Entering a whole buffer twice adds nothing until it is rebound.
        _unmarked[stage] &= ~slots;
        for (; slots; slots &= slots - 1)
            [_owner.outputs addObject:_buffers[stage][__builtin_ctz(slots)]];
    }
}
// Validate the argument range without mapping it. Counts can be authored
// by an earlier GPU command, even in this same command buffer.
- (uint64_t)indirectArguments:(id<MTLBuffer>)buffer offset:(NSUInteger)offset size:(NSUInteger)bytes {
    uint64_t handle = [_owner retainObject:buffer type:RNVBuffer.class];
    if (!handle) return 0;
    RNVNeedsTwin((RNVBuffer *)buffer);
    if (offset % 4 || !RNVWithin(offset, bytes, buffer.length)) {
        [_owner reject:@"Invalid indirect Metal argument range"];
        return 0;
    }
    return handle;
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)arguments
                         indirectBufferOffset:(NSUInteger)offset
                        threadsPerThreadgroup:(MTLSize)t {
    NSUInteger limit = RNMMaxThreads();
    if (_encoderKind != RNMBeginCompute || !t.width || !t.height || !t.depth ||
        t.width > limit / t.height / t.depth) {
        [_owner reject:@"Invalid indirect Metal threadgroup"];
        return;
    }
    uint64_t h = [self indirectArguments:arguments offset:offset size:sizeof(MTLDispatchThreadgroupsIndirectArguments)];
    if (!h) return;
    [self markShaderWrites];
    [_owner append:(RNMCommand){RNMDispatchIndirect, 0, {h, offset, t.width, t.height, t.depth}}];
}
- (void)drawPrimitives:(MTLPrimitiveType)kind
         indirectBuffer:(id<MTLBuffer>)arguments
   indirectBufferOffset:(NSUInteger)offset {
    if (_encoderKind != RNMBeginRender || kind > MTLPrimitiveTypeTriangleStrip) {
        [_owner reject:@"Invalid indirect Metal primitive"];
        return;
    }
    uint64_t h = [self indirectArguments:arguments offset:offset size:sizeof(MTLDrawPrimitivesIndirectArguments)];
    if (!h) return;
    [self markShaderWrites];
    [_owner append:(RNMCommand){RNMDrawIndirect, 0, {kind, h, offset}}];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)kind
                    indexType:(MTLIndexType)type
                  indexBuffer:(__unsafe_unretained id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexOffset
               indirectBuffer:(__unsafe_unretained id<MTLBuffer>)arguments
         indirectBufferOffset:(NSUInteger)offset {
    uint64_t indices = [_owner retainObject:indexBuffer type:RNVBuffer.class];
    if (!indices) return;
    RNVNeedsTwin((RNVBuffer *)indexBuffer);
    const NSUInteger stride = type == MTLIndexTypeUInt32 ? 4 : 2;
    if (_encoderKind != RNMBeginRender || kind > MTLPrimitiveTypeTriangleStrip ||
        type > MTLIndexTypeUInt32 || indexOffset % stride || indexOffset >= indexBuffer.length) {
        [_owner reject:@"Invalid indirect Metal index binding"];
        return;
    }
    uint64_t h = [self indirectArguments:arguments offset:offset size:sizeof(MTLDrawIndexedPrimitivesIndirectArguments)];
    if (!h) return;
    [self markShaderWrites];
    [_owner append:(RNMCommand){RNMDrawIndexedIndirect, 0, {kind, type, indices, indexOffset, h, offset}}];
}
- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)t {
    [self markShaderWrites];
    [_owner
        append:(RNMCommand){RNMDispatch, 0, {groups.width, groups.height, groups.depth, t.width, t.height, t.depth}}];
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)t {
    [self markShaderWrites];
    [_owner append:(RNMCommand){
                           RNMDispatch, 1, {threads.width, threads.height, threads.depth, t.width, t.height, t.depth}}];
}
- (MTLDispatchType)dispatchType {
    return MTLDispatchTypeSerial;
}
- (void)drawPrimitives:(MTLPrimitiveType)kind vertexStart:(NSUInteger)first vertexCount:(NSUInteger)n {
    [self drawPrimitives:kind vertexStart:first vertexCount:n instanceCount:1 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)kind
           vertexStart:(NSUInteger)first
           vertexCount:(NSUInteger)n
         instanceCount:(NSUInteger)instances {
    [self drawPrimitives:kind vertexStart:first vertexCount:n instanceCount:instances baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)kind
           vertexStart:(NSUInteger)first
           vertexCount:(NSUInteger)n
         instanceCount:(NSUInteger)instances
          baseInstance:(NSUInteger)base {
    if (!n || !instances) return;
    [self markShaderWrites];
    [_owner append:(RNMCommand){RNMDraw, 0, {kind, first, n, instances, base}}];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)kind
                   indexCount:(NSUInteger)n
                    indexType:(MTLIndexType)type
                  indexBuffer:(__unsafe_unretained id<MTLBuffer>)b
            indexBufferOffset:(NSUInteger)offset {
    [self drawIndexedPrimitives:kind
                     indexCount:n
                      indexType:type
                    indexBuffer:b
              indexBufferOffset:offset
                  instanceCount:1];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)kind
                   indexCount:(NSUInteger)n
                    indexType:(MTLIndexType)type
                  indexBuffer:(__unsafe_unretained id<MTLBuffer>)b
            indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances {
    [self drawIndexedPrimitives:kind
                     indexCount:n
                      indexType:type
                    indexBuffer:b
              indexBufferOffset:offset
                  instanceCount:instances
                     baseVertex:0
                   baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)kind
                   indexCount:(NSUInteger)n
                    indexType:(MTLIndexType)type
                  indexBuffer:(__unsafe_unretained id<MTLBuffer>)b
            indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    if (!n || !instances) return;
    const NSUInteger stride = type == MTLIndexTypeUInt32 ? 4 : 2;
    const uint64_t h = RNVRetain(_owner, b, RNVBuffer.class);
    const NSUInteger length = h ? ((RNVBuffer *)b)->_length : 0;
    if (!h || type > MTLIndexTypeUInt32 || offset % stride || offset > length || n > (length - offset) / stride) {
        [_owner reject:@"Invalid Metal index buffer"];
        return;
    }
    RNVNeedsTwin((RNVBuffer *)b);
    [self markShaderWrites];
    RNVEmit(_owner, &(RNMCommand){RNMDrawIndexed,
                                  0,
                                  {kind, n, type, h, offset, instances, (uint64_t)baseVertex, baseInstance}});
}
- (void)copyFromBuffer:(id<MTLBuffer>)src
          sourceOffset:(NSUInteger)from
              toBuffer:(id<MTLBuffer>)dst
     destinationOffset:(NSUInteger)to
                  size:(NSUInteger)n {
    uint64_t s = [_owner retainObject:src type:RNVBuffer.class], d = [_owner retainObject:dst
                                                                                             type:RNVBuffer.class];
    if (!s || !d || !RNVWithin(from, n, src.length) || !RNVWithin(to, n, dst.length)) {
        [_owner reject:@"Invalid Ready Metal buffer copy"];
        return;
    }
    [_owner.outputs write:(id)dst offset:to size:n];
    [_owner append:(RNMCommand){RNMCopyBuffer, 0, {s, from, d, to, n}}];
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    uint64_t h = [_owner retainObject:buffer type:RNVBuffer.class];
    if (!h || !RNVWithin(range.location, range.length, buffer.length)) {
        [_owner reject:@"Invalid buffer fill"];
        return;
    }
    [_owner.outputs write:(id)buffer offset:range.location size:range.length];
    [_owner append:(RNMCommand){RNMFillBuffer, 0, {h, range.location, range.length, value}}];
}
- (void)blit:(uint32_t)op
     texture:(id<MTLTexture>)texture
      origin:(MTLOrigin)origin
        size:(MTLSize)size
       slice:(NSUInteger)slice
       level:(NSUInteger)level
      buffer:(id<MTLBuffer>)buffer
      offset:(NSUInteger)offset
       pitch:(NSUInteger)pitch
       image:(NSUInteger)image
     options:(MTLBlitOption)options {
    uint64_t t = [_owner retainObject:texture type:RNVTexture.class];
    uint64_t b = [_owner retainObject:buffer type:RNVBuffer.class];
    if (!t || !b) return;
    RNVTexture *target = (id)texture;
    size_t bytes = [target requiredBytes:(MTLRegion){origin, size} pitch:pitch image:image level:level slice:slice];
    size_t unit = 0, rows = 0;
    if (options != MTLBlitOptionNone || !bytes || !RNVWithin(offset, bytes, buffer.length) ||
        !RNMTextureLayout(target.pixelFormat, 1, 1, &unit, &rows) || !unit || pitch % unit || offset % unit) {
        [_owner reject:@"Invalid Metal buffer and texture copy"];
        return;
    }
    size_t width = 0;
    if (op == RNMCopyTextureToBuffer &&
        !RNMTextureLayout(target.pixelFormat, size.width, size.height, &width, &rows)) {
        [_owner reject:@"Invalid Metal transfer layout"];
        return;
    }
    for (NSUInteger dz=0;dz<size.depth;dz++) {
        if (op == RNMCopyTextureToBuffer)
            [_owner.outputs write:(id)buffer rows:(RNVWrittenSpan){offset + dz*image, width, pitch, rows}];
        NSUInteger plane=target.textureType==MTLTextureType3D ? origin.z+dz : slice;
        [_owner append:(RNMCommand){op, 0, {t,origin.x,origin.y,size.width,size.height,b,
                                                 offset+dz*image,pitch,plane,level}}];
    }
}
- (void)copyFromTexture:(id<MTLTexture>)src
                 sourceSlice:(NSUInteger)s
                 sourceLevel:(NSUInteger)l
                sourceOrigin:(MTLOrigin)o
                  sourceSize:(MTLSize)n
                    toBuffer:(id<MTLBuffer>)dst
           destinationOffset:(NSUInteger)d
      destinationBytesPerRow:(NSUInteger)p
    destinationBytesPerImage:(NSUInteger)image
                     options:(MTLBlitOption)options {
    [self blit:RNMCopyTextureToBuffer
        texture:src
         origin:o
           size:n
          slice:s
          level:l
         buffer:dst
         offset:d
          pitch:p
          image:image
        options:options];
}
- (void)copyFromTexture:(id<MTLTexture>)src
                 sourceSlice:(NSUInteger)s
                 sourceLevel:(NSUInteger)l
                sourceOrigin:(MTLOrigin)o
                  sourceSize:(MTLSize)n
                    toBuffer:(id<MTLBuffer>)dst
           destinationOffset:(NSUInteger)d
      destinationBytesPerRow:(NSUInteger)p
    destinationBytesPerImage:(NSUInteger)image {
    [self blit:RNMCopyTextureToBuffer
        texture:src
         origin:o
           size:n
          slice:s
          level:l
         buffer:dst
         offset:d
          pitch:p
          image:image
        options:MTLBlitOptionNone];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src
           sourceOffset:(NSUInteger)offset
      sourceBytesPerRow:(NSUInteger)p
    sourceBytesPerImage:(NSUInteger)image
             sourceSize:(MTLSize)n
              toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)s
       destinationLevel:(NSUInteger)l
      destinationOrigin:(MTLOrigin)o
                options:(MTLBlitOption)options {
    [self blit:RNMCopyBufferToTexture
        texture:dst
         origin:o
           size:n
          slice:s
          level:l
         buffer:src
         offset:offset
          pitch:p
          image:image
        options:options];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src
           sourceOffset:(NSUInteger)offset
      sourceBytesPerRow:(NSUInteger)p
    sourceBytesPerImage:(NSUInteger)image
             sourceSize:(MTLSize)n
              toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)s
       destinationLevel:(NSUInteger)l
      destinationOrigin:(MTLOrigin)o {
    [self blit:RNMCopyBufferToTexture
        texture:dst
         origin:o
           size:n
          slice:s
          level:l
         buffer:src
         offset:offset
          pitch:p
          image:image
        options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(id<MTLTexture>)source
            sourceSlice:(NSUInteger)from
            sourceLevel:(NSUInteger)mip
           sourceOrigin:(MTLOrigin)start
             sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)destination
       destinationSlice:(NSUInteger)to
       destinationLevel:(NSUInteger)level
      destinationOrigin:(MTLOrigin)end {
    uint64_t src = [_owner retainObject:source type:RNVTexture.class];
    uint64_t dst = [_owner retainObject:destination type:RNVTexture.class];
    if (!src || !dst) return;
    if (source.pixelFormat != destination.pixelFormat ||
        ![(RNVTexture *)source containsRegion:(MTLRegion){start, size} level:mip slice:from] ||
        ![(RNVTexture *)destination containsRegion:(MTLRegion){end, size} level:level slice:to] ||
        (src == dst && from == to && level == mip)) {
        [_owner reject:@"Invalid Metal texture copy or overlapping subresources"];
        return;
    }
    uint32_t flags = ((uint32_t)size.width << 16) | (uint32_t)size.height;
    for (NSUInteger dz=0;dz<size.depth;dz++) {
        NSUInteger srcPlane=source.textureType==MTLTextureType3D ? start.z+dz : from;
        NSUInteger dstPlane=destination.textureType==MTLTextureType3D ? end.z+dz : to;
        [_owner append:(RNMCommand){RNMCopyTexture,flags,{src,srcPlane,mip,start.x,start.y,
                                                            dst,dstPlane,level,end.x,end.y}}];
    }
}
- (void)copyFromTexture:(id<MTLTexture>)source
            sourceSlice:(NSUInteger)from
            sourceLevel:(NSUInteger)mip
              toTexture:(id<MTLTexture>)destination
       destinationSlice:(NSUInteger)to
       destinationLevel:(NSUInteger)level
             sliceCount:(NSUInteger)slices
             levelCount:(NSUInteger)levels {
    if (![_owner retainObject:source type:RNVTexture.class] || ![_owner retainObject:destination
                                                                                        type:RNVTexture.class])
        return;
    RNVTexture *src = (id)source, *dst = (id)destination;
    if (!slices || !levels || !RNVWithin(from, slices, src.slices) || !RNVWithin(to, slices, dst.slices) ||
        !RNVWithin(mip, levels, src.mipmapLevelCount) || !RNVWithin(level, levels, dst.mipmapLevelCount) ||
        (src == dst && from < to + slices && to < from + slices && mip < level + levels && level < mip + levels)) {
        [_owner reject:@"Invalid Metal texture subresource ranges"];
        return;
    }
    for (NSUInteger i = 0; i < levels; i++) {
        MTLSize input = [src extentAtLevel:mip + i], output = [dst extentAtLevel:level + i];
        if (input.width != output.width || input.height != output.height) {
            [_owner reject:@"Metal texture copy requires matching mip dimensions"];
            return;
        }
        for (NSUInteger j = 0; j < slices; j++) {
            [self copyFromTexture:src
                      sourceSlice:from + j
                      sourceLevel:mip + i
                     sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:input
                        toTexture:dst
                 destinationSlice:to + j
                 destinationLevel:level + i
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            if (_owner.error) return;
        }
    }
}
- (void)copyFromTexture:(id<MTLTexture>)source toTexture:(id<MTLTexture>)destination {
    if (![_owner retainObject:source type:RNVTexture.class] || ![_owner retainObject:destination
                                                                                        type:RNVTexture.class])
        return;
    RNVTexture *src = (id)source, *dst = (id)destination;
    // The convenience overload starts at the first equally sized pair,
    // with level zero of the smaller image.
    NSUInteger s = 0, d = 0;
    while (s < src.mipmapLevelCount && d < dst.mipmapLevelCount) {
        MTLSize inSize = [src extentAtLevel:s], outSize = [dst extentAtLevel:d];
        if (inSize.width == outSize.width && inSize.height == outSize.height) {
            [self copyFromTexture:src
                      sourceSlice:0
                      sourceLevel:s
                        toTexture:dst
                 destinationSlice:0
                 destinationLevel:d
                       sliceCount:MIN(src.slices, dst.slices)
                       levelCount:MIN(src.mipmapLevelCount - s, dst.mipmapLevelCount - d)];
            return;
        }
        if (!d && inSize.width >= outSize.width && inSize.height >= outSize.height)
            s++;
        else if (!s && outSize.width >= inSize.width && outSize.height >= inSize.height)
            d++;
        else
            break;
    }
    [_owner reject:@"No matching Metal texture mip dimensions"];
}
- (void)optimizeTexture:(id<MTLTexture>)texture cpu:(BOOL)cpu scoped:(BOOL)scoped
                  slice:(NSUInteger)slice level:(NSUInteger)level {
    if (_encoderKind != RNMBeginBlit) {
        [_owner reject:@"Texture optimization requires a blit encoder"];
        return;
    }
    uint64_t handle = [_owner retainObject:texture type:RNVTexture.class];
    if (!handle) return;
    if (scoped && ![(RNVTexture *)texture containsSlice:slice level:level]) {
        [_owner reject:@"Invalid Metal texture optimization range"];
        return;
    }
    uint32_t flags = (cpu ? 1u : 0u) | (scoped ? 2u : 0u);
    [_owner append:(RNMCommand){RNMOptimizeTexture, flags, {handle, slice, level}}];
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture {
    [self optimizeTexture:texture cpu:NO scoped:NO slice:0 level:0];
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    [self optimizeTexture:texture cpu:NO scoped:YES slice:slice level:level];
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture {
    [self optimizeTexture:texture cpu:YES scoped:NO slice:0 level:0];
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    [self optimizeTexture:texture cpu:YES scoped:YES slice:slice level:level];
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    uint64_t h = [_owner retainObject:texture type:RNVTexture.class];
    if (!h) return;
    MTLPixelFormat format = texture.pixelFormat;
    if (!RNVColor(format) || format == MTLPixelFormatR32Float || format == MTLPixelFormatRG32Float ||
        format == MTLPixelFormatRGBA32Float) {
        [_owner reject:@"Ready Metal cannot generate mipmaps for this pixel format"];
        return;
    }
    if (texture.mipmapLevelCount > 1) [_owner append:(RNMCommand){RNMGenerateMipmaps, 0, {h}}];
}
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    // Mapped texture bytes are fetched synchronously on demand by getBytes.
    if (![_owner retainObject:texture type:RNVTexture.class] || ![(RNVTexture *)texture containsSlice:slice
                                                                                                    level:level])
        [_owner reject:@"Invalid Metal texture synchronization range"];
}
- (void)synchronizeResource:(id<MTLResource>)resource {
    if ([resource isKindOfClass:RNVBuffer.class]) {
        [_owner retainObject:resource type:RNVBuffer.class];
        [_owner.outputs addObject:(id)resource];
    } else
        [_owner retainObject:resource type:RNVTexture.class];
}
@end

// Each child records on its own thread. The parent owns all lifetime pins
// and is the only object that will submit. Replaying a fresh render pass
// per child preserves Metal's default state, in creation order, within one
// command buffer. The runtime can rejoin compatible Vulkan renderings.
@interface RNVRenderStream : RNVCommands {
    // An encoder left open outlives the parent's hold on what it has bound.
    NSMutableArray *_held;
}
@property(strong) RNVCommands *parent;
@end
@implementation RNVRenderStream
- (uint64_t)retainObject:(id)object type:(Class)type {
    uint64_t handle;
    @synchronized(_parent) {
        handle = [_parent retainObject:object type:type];
    }
    if (!handle) return 0;
    // The child's own set: its next use of the object takes no lock.
    RNVMapSet(&_seen, (__bridge const void *)object, 0);
    if (!_held) _held = [NSMutableArray new];
    [_held addObject:object];
    return handle;
}
- (void)declareHeapUse:(RNVHeap *)heap {
    // Read first: the parent pins at least the members of this generation.
    const NSUInteger generation = atomic_load_explicit(&heap->_generation, memory_order_acquire);
    @synchronized(_parent) {
        [_parent declareHeapUse:heap];
    }
    RNVMapSet(&_heapUses, (__bridge const void *)heap, generation);
}
@end

@interface RNVParallelRender : RNVObject <MTLParallelRenderCommandEncoder> {
    RNVCommands *_parent;
    RNVParallelBudget *_budget;
    RNVBuffer *_visibility;
    NSData *_header;
    NSMutableArray<RNVRenderStream *> *_streams;
    MTLStoreAction _store[10];
    uint16_t _overrides;
}
- (instancetype)initWithParent:(RNVCommands *)parent header:(NSData *)header visibility:(RNVBuffer *)visibility;
@end

@implementation RNVParallelRender
- (instancetype)initWithParent:(RNVCommands *)parent header:(NSData *)header visibility:(RNVBuffer *)visibility {
    if (!(self = [super init])) return nil;
    _parent = parent;
    _header = header;
    _visibility = visibility;
    _streams = [NSMutableArray new];
    _budget = [RNVParallelBudget new];
    atomic_init(&_budget->remaining, parent.remainingCommandBytes);
    return self;
}
- (void)pushDebugGroup:(NSString *)group {}
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string {}
- (id<MTLRenderCommandEncoder>)renderCommandEncoder {
    @synchronized(self) {
        if (!_parent) return nil;
        if (_streams.count >= 4096) {
            [_parent reject:@"Too many parallel render encoders"];
            return nil;
        }
        // Replay emits a private copy of the pass header per child.
        if (![_budget reserve:_header.length]) {
            RNVRejectRecording(_parent, RNVParallelHeaderLimit);
            return nil;
        }
        RNVRenderStream *stream = [RNVRenderStream new];
        stream.parent = _parent;
        stream.budget = _budget;
        stream.encoding = YES;
        stream.outputs = [RNVOutputs new];
        RNVEncoder *encoder = [RNVEncoder new];
        encoder.owner = stream;
        encoder.encoderKind = RNMBeginRender;
        encoder.visibilityBuffer = _visibility;
        [_streams addObject:stream];
        return encoder;
    }
}
- (void)store:(MTLStoreAction)action slot:(NSUInteger)slot {
    @synchronized(self) {
        if (slot >= 10 || action > MTLStoreActionStore) {
            [_parent reject:@"Invalid parallel render store action"];
            return;
        }
        _overrides |= 1u << slot;
        _store[slot] = action;
    }
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index {
    [self store:action slot:index < 8 ? index : NSUIntegerMax];
}
- (void)setDepthStoreAction:(MTLStoreAction)action { [self store:action slot:8]; }
- (void)setStencilStoreAction:(MTLStoreAction)action { [self store:action slot:9]; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)i {
    if (options || i >= 8) [_parent reject:@"Unsupported parallel color store options"];
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options {
    if (options) [_parent reject:@"Unsupported parallel depth store options"];
}
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options {
    if (options) [_parent reject:@"Unsupported parallel stencil store options"];
}
- (void)adjust:(uint64_t *)load slot:(unsigned)i first:(BOOL)first last:(BOOL)last {
    // Store is the next word in both the compact and the extended format.
    if (!first) load[0] = MTLLoadActionLoad;
    if (!last) load[1] = MTLStoreActionStore;
    else if (_overrides & (1u << i)) load[1] = _store[i];
}
- (void)replay:(RNVRenderStream *)stream first:(BOOL)first last:(BOOL)last {
    const RNMCommand *header = _header.bytes;
    for (NSUInteger j = 0; j < _header.length / sizeof(*header); ++j) {
        RNMCommand record = header[j];
        if (record.op == RNMAttachment) {
            [self adjust:&record.args[3] slot:record.flags first:first last:last];
        } else if (record.op == RNMBeginRender) {
            [self adjust:&record.args[1] slot:0 first:first last:last];
            if (record.args[7]) [self adjust:&record.args[8] slot:8 first:first last:last];
        }
        [_parent append:record];
    }
    if (!stream) {
        // A parent with no children still performs the attachment actions.
        [_parent append:(RNMCommand){.op = RNMEndEncoding}];
        return;
    }
    const NSUInteger base = _parent->_blobBuffer.length;
    const size_t inlined = stream->_blobBuffer.length;
    if (![_parent reserveCommandBytes:inlined]) return;
    if (inlined) memcpy(RNVExtend(&_parent->_blobBuffer, inlined), stream->_blobBuffer.bytes, inlined);
    const RNMCommand *records = (const RNMCommand *)stream->_recordBuffer.bytes;
    for (NSUInteger j = 0; j < stream->_recordBuffer.length / sizeof(*records); ++j) {
        RNMCommand record = records[j];
        RNVRebase(&record, base);
        [_parent append:record];
        if (_parent.error) return;
    }
    [_parent.outputs merge:stream.outputs];
}
- (void)endEncoding {
    @synchronized(self) {
        if (!_parent) return;
        for (RNVRenderStream *s in _streams) {
            if (s.encoding || !s->_recordBuffer.length) {
                [_parent reject:@"A parallel child encoder is still open"];
                break;
            }
            if (s.error) {
                if (!_parent.error) _parent.error = s.error;
                break;
            }
        }
        NSUInteger count = _streams.count;
        if (!count && !_parent.error) [self replay:nil first:YES last:YES];
        for (NSUInteger i = 0; i < count && !_parent.error; ++i)
            [self replay:_streams[i] first:i == 0 last:i + 1 == count];
        _parent.encoding = NO;
        _streams = nil;
        _visibility = nil;
        _header = nil;
        _parent = nil;
    }
}
@end

static void RNVUnpinAllocations(NSSet<RNVObject *> *objects) {
    const Class buffers = RNVBuffer.class, images = RNVTexture.class, groups = RNVHeapBuffers.class;
    for (RNVObject *object in objects) {
        const Class type = object_getClass(object);
        if (type == buffers || type == images) {
            if (((RNVResource *)object)->_ownerHeap) [(RNVResource *)object unpin];
        } else if (type == groups) {
            [(RNVHeapBuffers *)object leave];
        }
    }
}

// Multiple declarations may contain the same buffer. Each capture has its
// own upload set, outputs are sets and delay registration is counted.
// Use the identical walk for registration and retirement, including buffers
// not yet mapped when an event wait was encoded.
static BOOL RNVVisitBuffers(NSSet<RNVObject *> *resources, BOOL (^visit)(RNVBuffer *)) {
    // Every caller concerns staged buffers only.
    if (!atomic_load_explicit(&RNVStagedBuffers, memory_order_relaxed)) return YES;
    for (RNVObject *object in resources) {
        if ([object isKindOfClass:RNVHeapBuffers.class]) {
            for (RNVBuffer *buffer in ((RNVHeapBuffers *)object)->_items)
                if (!visit(buffer)) return NO;
        } else if ([object isKindOfClass:RNVBuffer.class] && !((RNVBuffer *)object).direct &&
                   !visit((RNVBuffer *)object)) return NO;
    }
    return YES;
}
// The renderer returns one FIFO receipt per deferred submission. Keep the
// command, its resources and its epoch alive until that receipt is consumed.
enum { RNVFlightLimit = 4 };
static NSMutableArray<RNVCommands *> *RNVFlights(void) {
    static NSMutableArray<RNVCommands *> *flights;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ flights = [NSMutableArray arrayWithCapacity:RNVFlightLimit]; });
    return flights;
}

static BOOL RNVFinishOldestFlight(BOOL poll) {
    NSMutableArray<RNVCommands *> *flights = RNVFlights();
    RNVCommands *command = flights.firstObject;
    if (!command) return YES;
    uint64_t ns = 0;
    uint64_t started = RNPNow();
    BOOL ok = poll ? RNMPoll(&ns) : RNMDrain(&ns);
    if (poll && ok && ns == UINT64_MAX) return NO;
    if (started) RNPRecord(16, started, RNPNow(), ns, ok, flights.count - 1, poll);
    [flights removeObjectAtIndex:0];
    [command finishFlightWithReceipt:ok duration:ns];
    return YES;
}

static void RNVScheduleFlightDrain(void) {
    static BOOL scheduled;
    static uint64_t delay = 200 * NSEC_PER_USEC;
    if (scheduled) return;
    scheduled = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay), RNVSubmissionQueue(), ^{
        @autoreleasepool {
            scheduled = NO;
            BOOL progressed = NO;
            while (RNVFlights().count && RNVFinishOldestFlight(YES)) progressed = YES;
            delay = progressed || !RNVFlights().count ? 200 * NSEC_PER_USEC : MIN(delay * 2, NSEC_PER_MSEC);
            if (RNVFlights().count) RNVScheduleFlightDrain();
        }
    });
}

@implementation RNVCommands
- (void)dealloc {
    // Includes an encoded command that the application never committed.
    RNVEndEpoch(_epoch);
    RNVUnpinAllocations(_resources);
    if (_recordBuffer.capacity) RNVRecycle(_recordBuffer.bytes, _recordBuffer.capacity);
    if (_blobBuffer.capacity) RNVRecycle(_blobBuffer.bytes, _blobBuffer.capacity);
    RNVMapClear(&_seen);
    RNVMapClear(&_heapUses);
    if (_status < MTLCommandBufferStatusCommitted) {
        if (_scheduleGroup) dispatch_group_leave(_scheduleGroup);
        if (_status == MTLCommandBufferStatusEnqueued) dispatch_semaphore_signal(_commandQueue.slots);
        // Keep a discarded enqueue reservation between its two neighbors.
        dispatch_group_t submission = _submissionGroup;
        if (_predecessor)
            dispatch_group_notify(_predecessor, RNVSubmissionQueue(), ^{dispatch_group_leave(submission);});
        else if (submission)
            dispatch_group_leave(submission);
    }
}
// What the declaration reaches lives as long as this epoch. Only staged
// members are visited, so elsewhere this takes no lock of the heap's.
- (void)declareHeapUse:(RNVHeap *)heap {
    if (!_epoch) _epoch = RNVEpoch(nil, NO);
    uint64_t declared = atomic_load(&heap->_declaredAt);
    while (declared < _epoch.opened && !atomic_compare_exchange_weak(&heap->_declaredAt, &declared, _epoch.opened)) {}
    const RNVMapSlot *last = RNVMapFind(&_heapUses, (__bridge const void *)heap);
    const NSUInteger pinned = last ? last->value : 0;
    const NSUInteger current = atomic_load_explicit(&heap->_generation, memory_order_acquire) == pinned
        ? pinned : [heap pinStagedIn:_resources after:pinned];
    if (!last || current != pinned) RNVMapSet(&_heapUses, (__bridge const void *)heap, current);
}
- (instancetype)initWithQueue:(RNVQueue *)queue {
    self = [super init];
    if (self) {
        _commandQueue = queue;
        _resources = [NSMutableSet new];
        _outputs = [RNVOutputs new];
        _scheduled = [NSMutableArray new];
        _completed = [NSMutableArray new];
        _scheduleGroup = dispatch_group_create();
        dispatch_group_enter(_scheduleGroup);
        _completionGroup = dispatch_group_create();
        dispatch_group_enter(_completionGroup);
        _submissionGroup = dispatch_group_create();
        dispatch_group_enter(_submissionGroup);
    }
    return self;
}
- (BOOL)retainedReferences {
    return YES;
}
- (MTLCommandBufferErrorOption)errorOptions {
    return MTLCommandBufferErrorOptionNone;
}
- (CFTimeInterval)kernelStartTime {
    return 0;
}
- (CFTimeInterval)kernelEndTime {
    return 0;
}
- (void)pushDebugGroup:(NSString *)group {
}
- (void)popDebugGroup {
}
- (void)reject:(NSString *)why {
    if (!self.error) self.error = RNVError(why);
}
- (uint64_t)retainObject:(id)object type:(Class)type {
    if (![object isKindOfClass:type] || ![(RNVObject *)object handle]) {
        [self reject:@"Foreign or invalid Ready Metal object"];
        return 0;
    }
    if ([object isKindOfClass:RNVTexture.class]) {
        RNVTexture *texture = object;
        id root = texture.rootResource;
        if (root != texture) {
            BOOL linear=[root isKindOfClass:RNVBuffer.class];
            if (![self retainObject:root type:linear ? RNVBuffer.class : RNVTexture.class]) return 0;
            if (linear && (!texture.usage || (texture.usage & (MTLTextureUsageShaderWrite |
                MTLTextureUsageRenderTarget | MTLTextureUsageShaderAtomic)))) [self.outputs addObject:root];
        }
    }
    if ([object isKindOfClass:RNVResource.class] && ((RNVResource *)object).ownerHeap) {
        if (![(RNVResource *)object pinIn:self.resources]) {
            [self reject:@"Retired Metal heap allocation"];
            return 0;
        }
    } else
        [self.resources addObject:object];
    const uint64_t handle = [(RNVObject *)object handle];
    RNVMapSet(&_seen, (__bridge const void *)object, 0);
    return handle;
}
- (NSUInteger)remainingCommandBytes {
    return RNVCommandByteLimit - _encodedBytes;
}
- (BOOL)reserveCommandBytes:(NSUInteger)bytes {
    if (self.error) return NO;
    if (self.status >= MTLCommandBufferStatusCommitted) {
        return RNVRejectRecording(self, RNVRecordAfterCommit);
    }
    if (!self.encoding) {
        return RNVRejectRecording(self, RNVRecordWithoutEncoder);
    }
    if (!RNVWithin(_encodedBytes, bytes, RNVCommandByteLimit)) {
        return RNVRejectRecording(self, RNVRecordLimit);
    }
    _encodedBytes += bytes;
    if (_budget && ![_budget reserve:bytes]) return RNVRejectRecording(self, RNVParallelRecordLimit);
    return YES;
}
- (void)append:(RNMCommand)record {
    RNVEmit(self, &record);
}
- (RNVEncoder *)start:(RNMCommand)record {
    if (self.encoding || self.status >= MTLCommandBufferStatusCommitted) {
        [self reject:@"Metal encoders must execute sequentially"];
        return nil;
    }
    self.encoding = YES;
    [self append:record];
    RNVEncoder *encoder = [RNVEncoder new];
    encoder.owner = self;
    encoder.encoderKind = record.op == RNMRenderSubresource ? RNMBeginRender : record.op;
    return encoder;
}
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)pass {
    // Reuse ordinary attachment validation and retain the same objects.
    // Header fields are copied now, independent of later descriptor edits.
    const size_t start = _recordBuffer.length;
    RNVEncoder *template = (id)[self renderCommandEncoderWithDescriptor:pass];
    if (!template || self.error || _recordBuffer.length <= start) return nil;
    NSData *header = [NSData dataWithBytes:_recordBuffer.bytes + start length:_recordBuffer.length - start];
    // The validation template is not submitted. Its actual replay copies
    // are charged against the same budget as the children's commands.
    if (header.length > _encodedBytes) {
        RNVRejectRecording(self, RNVInvalidHeaderBudget);
        return nil;
    }
    _encodedBytes -= header.length;
    _recordBuffer.length = start;
    return [[RNVParallelRender alloc] initWithParent:self header:header visibility:template.visibilityBuffer];
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)pass {
    MTLRenderPassDepthAttachmentDescriptor *depth = pass.depthAttachment;
    MTLRenderPassStencilAttachmentDescriptor *stencil = pass.stencilAttachment;
    if (!pass || pass.renderTargetArrayLength > 1 || pass.defaultRasterSampleCount > 1 ||
        (depth.texture && stencil.texture &&
         (depth.texture != stencil.texture || depth.level != stencil.level || depth.slice != stencil.slice))) {
        [self reject:@"Unsupported Metal render pass or separate depth/stencil views"];
        return nil;
    }
    // Preserve Metal output locations. Depth and stencil may share a texture
    // but their load, clear and store operations are independent.
    RNMCommand records[10] = {0};
    NSUInteger width = 0, height = 0;
    BOOL extended = !pass.colorAttachments[0].texture || stencil.texture;
    for (unsigned i = 0; i < 10; ++i) {
        MTLRenderPassAttachmentDescriptor *attachment;
        if (i < 8) attachment = pass.colorAttachments[i];
        else if (i == 8) attachment = depth;
        else attachment = stencil;
        if (attachment.resolveTexture || attachment.depthPlane ||
            (!attachment.texture && (attachment.level || attachment.slice))) {
            [self reject:@"Invalid Metal attachment or unsupported resolve"];
            return nil;
        }
        if (!attachment.texture) continue;
        uint64_t handle = [self retainObject:attachment.texture type:RNVTexture.class];
        if (!handle) return nil;
        RNVTexture *texture = (id)attachment.texture;
        MTLPixelFormat format = texture.pixelFormat;
        BOOL supported = i < 8 ? RNVColor(format) : i == 8 ? RNVDepthFormat(format) : RNVStencilFormat(format);
        if (!supported || (texture.usage && !(texture.usage & MTLTextureUsageRenderTarget)) ||
            ![texture containsSlice:attachment.slice level:attachment.level] ||
            attachment.loadAction > MTLLoadActionClear ||
            (attachment.storeAction > MTLStoreActionStore && attachment.storeAction != MTLStoreActionUnknown)) {
            [self reject:@"Unsupported Ready Metal attachment, subresource or action"];
            return nil;
        }
        MTLSize size = [texture extentAtLevel:attachment.level];
        if (!width || size.width < width) width = size.width;
        if (!height || size.height < height) height = size.height;
        RNMCommand record = {RNMAttachment, i, {handle, attachment.slice, attachment.level,
                                                attachment.loadAction, attachment.storeAction}};
        if (i < 8) {
            if (i) extended = YES;
            MTLClearColor c = pass.colorAttachments[i].clearColor;
            record.args[5] = RNVFloat(c.red);
            record.args[6] = RNVFloat(c.green);
            record.args[7] = RNVFloat(c.blue);
            record.args[8] = RNVFloat(c.alpha);
        } else if (i == 8) {
            record.args[5] = RNVFloat(depth.clearDepth);
        } else {
            record.args[5] = stencil.clearStencil;
        }
        records[i] = record;
    }
    // Vertex-only passes may have no attachments. Such a pass needs
    // an explicit render extent, never an invented color target.
    const BOOL empty = !width && !height;
    if (empty ? (!pass.renderTargetWidth || !pass.renderTargetHeight ||
                 pass.renderTargetWidth > 16384 || pass.renderTargetHeight > 16384)
              : (pass.renderTargetWidth > width || pass.renderTargetHeight > height)) {
        [self reject:@"Invalid Ready Metal render extent"];
        return nil;
    }
    id<MTLBuffer> visibility = pass.visibilityResultBuffer;
    if (extended || pass.renderTargetWidth || pass.renderTargetHeight || visibility) {
        uint64_t results = 0, resultType = 0;
        if (visibility) {
            results = [self retainObject:visibility type:RNVBuffer.class];
            if (!results) return nil;
            if (@available(macOS 26.0, *)) resultType = pass.visibilityResultType;
            if (visibility.length < 8 || resultType > 1) {
                [self reject:@"Invalid Metal visibility result buffer"];
                return nil;
            }
        }
        RNVEncoder *encoder = nil;
        for (unsigned i = 0; i < 10; ++i) {
            if (!records[i].op) continue;
            if (encoder) [self append:records[i]];
            else {
                encoder = [self start:records[i]];
                if (!encoder) return nil;
                encoder.encoderKind = RNMBeginRender;
            }
        }
        encoder.visibilityBuffer = (RNVBuffer *)visibility;
        RNMCommand begin = {RNMBeginAttachments, 0,
                            {pass.renderTargetWidth, pass.renderTargetHeight, results, resultType}};
        if (empty) {
            encoder = [self start:begin];
            encoder.encoderKind = RNMBeginRender;
            encoder.visibilityBuffer = (RNVBuffer *)visibility;
        } else {
            [self append:begin];
        }
        return encoder;
    }
    // Keep the compact wire format for the common single-target pass.
    const uint64_t *c = records[0].args, *z = records[8].args;
    RNMCommand begin = {RNMBeginRender, (uint32_t)z[5],
                        {c[0], c[3], c[4], c[5], c[6], c[7], c[8], z[0], z[3], z[4]}};
    if (!(c[1] || c[2] || z[1] || z[2])) return [self start:begin];
    RNVEncoder *encoder = [self start:(RNMCommand){RNMRenderSubresource, 0, {c[1], c[2], z[1], z[2]}}];
    if (encoder) [self append:begin];
    return encoder;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return [self start:(RNMCommand){.op = RNMBeginCompute}];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type {
    if (type == MTLDispatchTypeSerial) return [self computeCommandEncoder];
    if (type == MTLDispatchTypeConcurrent)
        return [self start:(RNMCommand){RNMBeginCompute, (uint32_t)MTLDispatchTypeConcurrent, {0}}];
    [self reject:@"Invalid Metal dispatch type"];
    return nil;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)pass {
    return [self computeCommandEncoderWithDispatchType:pass.dispatchType];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    return [self start:(RNMCommand){.op = RNMBeginBlit}];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)pass {
    return [self blitCommandEncoder];
}
- (void)present:(id<MTLDrawable>)drawable mode:(uint32_t)mode time:(CFTimeInterval)time {
    if (self.target || ![drawable conformsToProtocol:@protocol(RNMHostedDrawable)] || !isfinite(time) || time < 0 ||
        self.status >= MTLCommandBufferStatusCommitted) {
        [self reject:@"Invalid Ready Metal drawable"];
        return;
    }
    self.target = (id)drawable;
    [self retainObject:self.target.texture type:RNVTexture.class];
    self.presentMode = mode;
    self.presentTime = time;
}
- (void)presentDrawable:(id<MTLDrawable>)drawable {
    [self present:drawable mode:RHG_PRESENT_NORMAL time:0];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)t {
    [self present:drawable mode:RHG_PRESENT_AT_TIME time:t];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)t {
    [self present:drawable mode:RHG_PRESENT_MIN_DURATION time:t];
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)handler {
    if (handler) [self.scheduled addObject:[handler copy]];
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler {
    if (handler) [self.completed addObject:[handler copy]];
}
- (void)encodeEvent:(id<MTLEvent>)event value:(uint64_t)value signal:(BOOL)signal {
    if (self.encoding || self.status >= MTLCommandBufferStatusCommitted ||
        ![event isKindOfClass:RNVEvent.class] || _events.count >= 65536) {
        [self reject:@"Invalid Metal event or event placement"];
        return;
    }
    if (!_events) _events = [NSMutableArray new];
    RNVEventBoundary *step = [RNVEventBoundary new];
    step.event = (RNVEvent *)event;
    step.value = value;
    step.signal = signal;
    if (!signal) _hasWait = YES;
    if (_recordBuffer.length) {
        step.records = RNVSeal(&_recordBuffer);
        step.blob = RNVSeal(&_blobBuffer);
        step.outputs = _outputs;
        // Keep _encodedBytes: the segment is retained until submission.
        _outputs = [RNVOutputs new];
        // What the next segment writes has to reach its own outputs.
        RNVMapClear(&_seen);
    }
    [_events addObject:step];
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    [self encodeEvent:event value:value signal:YES];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    [self encodeEvent:event value:value signal:NO];
}
- (void)enqueue {
    if (self.status != MTLCommandBufferStatusNotEnqueued) return;
    uint64_t started = RNPNow();
    dispatch_semaphore_wait(self.commandQueue.slots, DISPATCH_TIME_FOREVER);
    if (started) RNPRecord(18, started, RNPNow(), 0, 0, 0, 0);
    _predecessor = [self.commandQueue reserve:_submissionGroup];
    self.status = MTLCommandBufferStatusEnqueued;
}
// Associate captures with the bindings encoded in this Metal command.
// An exported address or a heap declaration alone does not prove a shader
// dereferenced the buffer. Do not copy inline bytes, arguments or addresses.
static void RNVTraceBindings(NSData *data, uint64_t command, uint64_t stamp) {
    const RNMCommand *items = data.bytes;
    for (NSUInteger i = 0; i < data.length / sizeof(RNMCommand); ++i) {
        const RNMCommand *record = &items[i];
        const uint64_t *a = record->args;
        uint64_t id = 0, info = 0;
        switch (record->op) {
        case RNMBuffer: id = a[1]; info = ((uint64_t)record->flags << 32) | a[0]; break;
        case RNMUseResource:
            if (!record->flags) { id = a[0]; info = (a[2] << 32) | a[1]; }
            break;
        case RNMUseHeap: id = a[0]; info = a[1]; break;
        case RNMDrawIndexed: id = a[3]; break;
        case RNMDrawIndexedIndirect:
            if (a[2]) RNPRecord(44, stamp, stamp, command, a[2], RNMDrawIndexed, 0);
            id = a[4]; break;
        case RNMDispatchIndirect: id = a[0]; break;
        case RNMDrawIndirect: id = a[1]; break;
        case RNMCopyBuffer:
            if (a[0]) RNPRecord(44, stamp, stamp, command, a[0], RNMCopyBuffer, 0);
            id = a[2]; info = 1; break;
        case RNMFillBuffer: id = a[0]; break;
        case RNMCopyBufferToTexture:
        case RNMCopyTextureToBuffer: id = a[5]; break;
        case RNMBeginAttachments: id = a[2]; break;
        default: break;
        }
        if (id) RNPRecord(44, stamp, stamp, command, id, record->op, info);
    }
}

- (NSArray<RNVUpload> *)captureUploads {
    uint64_t started = RNPNow();
    // Nothing to scan. A profiled synchronous session still records its row.
    if (!atomic_load_explicit(&RNVStagedBuffers, memory_order_relaxed) && (_async || !started)) return @[];
    NSUInteger visited = 0;
    NSMutableOrderedSet<RNVBuffer *> *mapped = nil;
    for (RNVObject *object in _resources) {
        if ([object isKindOfClass:RNVHeapBuffers.class]) {
            RNVHeapBuffers *group = (RNVHeapBuffers *)object;
            if (started) visited += group->_items.count;
            NSArray<RNVBuffer *> *items = [group mappedItems];
            if (items.count) {
                if (!mapped) mapped = [NSMutableOrderedSet new];
                [mapped addObjectsFromArray:items];
            }
        } else if ([object isKindOfClass:RNVBuffer.class]) {
            if (started) visited++;
            RNVBuffer *buffer = (RNVBuffer *)object;
            if (atomic_load_explicit(&buffer->_cpuVisible, memory_order_acquire)) {
                if (!mapped) mapped = [NSMutableOrderedSet new];
                [mapped addObject:buffer];
            }
        }
    }
    NSUInteger length = 0;
    for (RNVBuffer *buffer in mapped) length += buffer.length;
    NSUInteger count = mapped.count;
    if (!count) {
        if (started && !_async) RNPRecord(10, started, RNPNow(), visited, 0, 0, 0);
        return @[];
    }
    static _Atomic uint64_t sequence;
    uint64_t capture = started ? atomic_fetch_add_explicit(&sequence, 1, memory_order_relaxed) + 1 : 0;
    if (capture && !_profileCommand) {
        _profileCommand = capture;
        for (RNVEventBoundary *point in _events) {
            RNVTraceBindings(point.records, capture, started);
            [point.outputs traceWriteCandidates:capture at:started];
        }
        RNVTraceBindings(self.records, capture, started);
        [self.outputs traceWriteCandidates:capture at:started];
    }
    NSMutableArray<RNVUpload> *uploads = [NSMutableArray new];
    BOOL parallel = length >= RNVDirtyParallelThreshold &&
                    !dispatch_semaphore_wait(RNVCaptureTeam(), DISPATCH_TIME_NOW);
    RNVUpload __strong *results = parallel && count > 1 ? (__strong RNVUpload *)calloc(count, sizeof(*results)) : NULL;
    if (results) {
        NSArray<RNVBuffer *> *buffers = mapped.array;
        // Workers touch distinct buffers. Transfers retain capture order.
        __block _Atomic NSUInteger next = 0;
        dispatch_apply(MIN(count, (NSUInteger)RNVDirtyShards), DISPATCH_APPLY_AUTO, ^(size_t shard) {
            @autoreleasepool {
                NSUInteger i;
                while ((i = atomic_fetch_add_explicit(&next, 1, memory_order_relaxed)) < count)
                    results[i] = [buffers[i] snapshotWithParallelScan:NO capture:capture];
            }
        });
        for (NSUInteger i = 0; i < count; i++) {
            if (results[i]) [uploads addObject:results[i]];
            results[i] = nil;
        }
        free(results);
    } else {
        for (RNVBuffer *buffer in mapped) {
            RNVUpload upload = [buffer snapshotWithParallelScan:parallel capture:capture];
            if (upload) [uploads addObject:upload];
        }
    }
    if (parallel) dispatch_semaphore_signal(RNVCaptureTeam());
    if (started) {
        uint64_t end = RNPClock();
        RNPRecord(10, started, end, visited, count, length, uploads.count);
        RNPRecord(43, started, end, capture, _profileCommand, count, parallel);
    }
    return uploads;
}
- (void)prepareUploads {
    BOOL overlaps = NO;
    if (_hasWait || atomic_load(&RNVDeferredCommands)) {
        NSCountedSet *buffers = RNVDelayedBuffers();
        @synchronized(buffers) {
            overlaps = !RNVVisitBuffers(_resources, ^BOOL(RNVBuffer *buffer) {
                return ![buffers containsObject:buffer];
            });
            if (_hasWait || overlaps) {
                RNVVisitBuffers(_resources, ^BOOL(RNVBuffer *buffer) {
                    [buffers addObject:buffer];
                    self->_deferred = YES;
                    return YES;
                });
                if (_deferred) atomic_fetch_add(&RNVDeferredCommands,1);
            }
        }
    }
    if (!overlaps && (!_hasWait || _events.firstObject.records.length))
        _uploads = [self captureUploads];
}
- (void)retireUploads {
    if (!_deferred) return;
    NSCountedSet *buffers=RNVDelayedBuffers();
    @synchronized(buffers) {
        RNVVisitBuffers(_resources, ^BOOL(RNVBuffer *buffer) {
            [buffers removeObject:buffer];
            return YES;
        });
        atomic_fetch_sub(&RNVDeferredCommands,1);
        _deferred=NO;
    }
}
- (BOOL)flushUploads {
    if (!RNMConnected()) {
        [self reject:@"Ready Metal renderer disconnected"];
        return NO;
    }
    if (!_uploads) _uploads = [self captureUploads];
    uint64_t started = RNPNow();
    NSUInteger count = _uploads.count;
    BOOL ok = YES;
    for (RNVUpload upload in _uploads) {
        if (!upload()) {
            [self reject:nil];
            ok = NO;
            break;
        }
    }
    _uploads = @[];
    if (started && count) RNPRecord(11, started, RNPNow(), count, ok, 0, 0);
    return ok;
}
- (BOOL)submitSegment:(NSData *)records bytes:(NSData *)blob outputs:(RNVOutputs *)outputs {
    if (!records.length) {
        if (RNMConnected()) return YES;
        [self reject:@"Ready Metal renderer disconnected"];
        return NO;
    }
    if (![self flushUploads]) return NO;
    uint64_t started = RNPNow();
    uint64_t ns = 0;
    BOOL ok = RNMSubmit(records.bytes, records.length / sizeof(RNMCommand), blob.bytes, blob.length, &ns);
    if (started) RNPRecord(12, started, RNPNow(), records.length / sizeof(RNMCommand), blob.length, ns, ok);
    if (!ok) {
        [self reject:nil];
        return NO;
    }
    // Never charge an event wait to the GPU. Without timestamps from every
    // nonempty submission there is no measured duration for this buffer.
    if (!ns || ns > UINT64_MAX - _gpuNanoseconds) _missingGPUTime = YES;
    if (!_missingGPUTime) {
        _gpuNanoseconds += ns;
        _lastGPUReceipt = CACurrentMediaTime();
    }
    started = RNPNow();
    // Explicit useResource:Write and writable linear views are already in
    // outputs. An unbound store may additionally reach an exported address
    // through any argument table. Include late members of declared heaps,
    // without treating the table's own bytes as an indirect destination.
    if (outputs.writesIndirectly) {
        RNVVisitBuffers(_resources, ^BOOL(RNVBuffer *buffer) {
            [outputs considerIndirectTarget:buffer];
            return YES;
        });
    }
    ok = [outputs readBack];
    if (started) RNPRecord(13, started, RNPNow(), outputs.needsReadback, ok, 0, 0);
    if (!ok) [self reject:nil];
    return ok;
}
- (void)releaseSubmission {
    if (_submissionReleased) return;
    _submissionReleased = YES;
    dispatch_group_leave(_submissionGroup);
}
- (void)retire {
    [self retireUploads];
    RNVEndEpoch(_epoch);
    _epoch = nil;
    RNVUnpinAllocations(self.resources);
    self.status = self.error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
    if (self.error) {
        if (!_presentationAttempted && [self.target respondsToSelector:@selector(rnmPresentationFailed)])
            [self.target rnmPresentationFailed];
        static dispatch_once_t reportOnce;
        dispatch_once(&reportOnce, ^{ NSLog(@"Ready Metal command submission failed"); });
    }
    dispatch_semaphore_signal(self.commandQueue.slots);
    for (MTLCommandBufferHandler handler in self.completed)
        handler(self);
    self.completed = nil;
    self.resources = nil;
    self.outputs = nil;
    self.target = nil;
    self.records = nil;
    self.blob = nil;
    _events = nil;
    _uploads = nil;
    _runSignals = nil;
    _waitEvent = nil;
    if (_committedAt) RNPRecord(14, _committedAt, RNPNow(), _encodedBytes, _gpuNanoseconds, !!self.error, _nextStep);
    dispatch_group_leave(self.completionGroup);
    [self releaseSubmission];
}
- (BOOL)canDefer {
    return !self.error && !_deferred && !_events.count && !self.target && self.records.length &&
           !self.outputs.needsReadback && RNMDeferredSupported();
}
- (void)submitFlight {
    NSMutableArray<RNVCommands *> *flights = RNVFlights();
    if (flights.count >= RNVFlightLimit) RNVFinishOldestFlight(NO);
    BOOL ok = [self flushUploads];
    uint64_t started = RNPNow();
    if (ok) {
        ok = RNMSubmitDeferred(self.records.bytes, self.records.length / sizeof(RNMCommand),
                               self.blob.bytes, self.blob.length);
        if (!ok) [self reject:nil];
    }
    if (started) RNPRecord(15, started, RNPNow(), self.records.length / sizeof(RNMCommand), self.blob.length, flights.count, ok);
    if (!ok) {
        while (flights.count) RNVFinishOldestFlight(NO);
        [self retire];
        return;
    }
    BOOL wasEmpty = !flights.count;
    [flights addObject:self];
    [self releaseSubmission];
    if (wasEmpty) RNVScheduleFlightDrain();
}
- (void)finishFlightWithReceipt:(BOOL)ok duration:(uint64_t)ns {
    if (!ok) [self reject:nil];
    if (ok && ns) {
        _gpuNanoseconds = ns;
        self.GPUEndTime = CACurrentMediaTime();
        self.GPUStartTime = self.GPUEndTime - (double)ns / 1e9;
    }
    [self retire];
}
// A parked continuation owns no worker thread. Its notification is removed
// on timeout or loss. All continuations and expiry checks run on the serial
// submission queue, so exactly one resumes or fails the command buffer.
- (void)checkWait:(RNVEventNotification *)notice until:(CFTimeInterval)deadline {
    if (_waiting != notice) return;
    BOOL disconnected = !RNMConnected() || atomic_load(&RNVRendererLost);
    if (disconnected || CACurrentMediaTime() >= deadline) {
        if (!disconnected && [_waitEvent reached:_waitValue]) return; // callback already queued
        [_waitEvent remove:notice];
        _waiting = nil;
        if (_parkedAt) RNPRecord(17, _parkedAt, RNPNow(), _nextStep + _async, 0, 0, 0);
        [self reject:disconnected ? @"Ready Metal renderer disconnected" : @"Ready Metal event timed out"];
        if (_async) [self finishPosting];
        else [self retire];
        return;
    }
    __weak RNVCommands *weak = self;
    __weak RNVEventNotification *pending = notice;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100*NSEC_PER_MSEC), RNVSubmissionQueue(), ^{
        RNVEventNotification *active = pending;
        if (active) [weak checkWait:active until:deadline];
    });
}
- (void)parkOn:(RNVEvent *)event value:(uint64_t)value ofEvent:(BOOL)ofEvent {
    RNVEventNotification *notice = [RNVEventNotification new];
    notice.value = value;
    notice.gpu = YES;
    notice.queue = RNVSubmissionQueue();
    __weak RNVEventNotification *pending = notice;
    notice.handler = ^(id source, uint64_t current) {
        if (!self->_waiting || self->_waiting != pending) return;
        self->_waiting = nil;
        if (self->_parkedAt) RNPRecord(17, self->_parkedAt, RNPNow(), self->_nextStep + self->_async, 1, 0, 0);
        if (self->_async) [self advanceAsync];
        else [self advance];
    };
    _waiting = notice;
    _waitEvent = event;
    _waitValue = value;
    _parkedAt = ofEvent ? RNPNow() : 0;
    [event subscribe:notice];
    [self checkWait:notice until:CACurrentMediaTime() + 90.0];
}
- (void)advance {
    // An event continuation can run after other queues have submitted work.
    while (RNVFlights().count) RNVFinishOldestFlight(NO);
    while (!self.error && _nextStep < _events.count) {
        RNVEventBoundary *point = _events[_nextStep++];
        if (![self submitSegment:point.records bytes:point.blob outputs:point.outputs]) break;
        if (point.signal) {
            [point.event raiseTo:point.value];
        } else {
            // A CPU listener can edit mapped buffers between the signal
            // and its corresponding wait. Capture again only when resumed.
            _uploads = nil;
            if (point.event.currentValue >= point.value) continue;
            [self parkOn:point.event value:point.value ofEvent:YES];
            return;
        }
    }
    if (!self.error && [self submitSegment:self.records bytes:self.blob outputs:self.outputs]) {
        if (!_missingGPUTime && _gpuNanoseconds) {
            self.GPUEndTime = _lastGPUReceipt;
            self.GPUStartTime = self.GPUEndTime - (double)_gpuNanoseconds / 1e9;
        }
        _presentationAttempted = YES;
        NSString *failure = [self.target rnmPresentMode:self.presentMode time:self.presentTime
                                            gpuSeconds:_missingGPUTime ? 0 : (double)_gpuNanoseconds / 1e9];
        if (failure) [self reject:failure];
    }
    [self retire];
}

// ---- Asynchronous session ----------------------------------------------
- (void)markScheduled {
    if (self.status >= MTLCommandBufferStatusScheduled) return;
    self.status = MTLCommandBufferStatusScheduled;
    for (MTLCommandBufferHandler handler in self.scheduled)
        handler(self);
    self.scheduled = nil;
    dispatch_group_leave(self.scheduleGroup);
}
// The whole command buffer was encoded under RNVCommandByteLimit, so a joined
// run fits one submission.
- (void)join:(NSData *)records bytes:(NSData *)blob outputs:(RNVOutputs *)outputs {
    if (!records.length) return;
    if (!_run) {
        _run = records;
        _runBlob = blob;
        _runOutputs = outputs;
        _runOwned = NO;
        return;
    }
    // The recorded streams stay as they are: tracing still reads them.
    if (!_runOwned) {
        _run = [_run mutableCopy];
        _runBlob = [_runBlob mutableCopy];
        RNVOutputs *all = [RNVOutputs new];
        [all merge:_runOutputs];
        _runOutputs = all;
        _runOwned = YES;
    }
    NSMutableData *joined = (NSMutableData *)_run, *bytes = (NSMutableData *)_runBlob;
    const NSUInteger base = bytes.length, start = joined.length;
    [bytes appendData:blob];
    [joined appendData:records];
    RNMCommand *added = (RNMCommand *)((uint8_t *)joined.mutableBytes + start);
    for (NSUInteger i = 0; i < records.length / sizeof(*added); ++i) RNVRebase(&added[i], base);
    [_runOutputs merge:outputs];
}
// A readback keeps the edits that were frozen but not sent yet, so none may be
// sent while an earlier GPU write to that buffer is still to be read back. The
// same holds for a scan made now, after a wait or for a delayed buffer: it then
// sees what it saw when submissions were synchronous. The wait holds no thread.
- (BOOL)uploadsReady {
    const BOOL scan = !_uploads || _recapture;
    __block RNVBuffer *unread = nil;
    RNVVisitBuffers(_resources, ^BOOL(RNVBuffer *buffer) {
        if (!buffer->_written || [buffer->_written reached:buffer->_writesPosted] ||
            (!scan && !buffer.hasFrozenEdits)) return YES;
        unread = buffer;
        return NO;
    });
    if (unread) {
        [self parkOn:unread->_written value:unread->_writesPosted ofEvent:NO];
        return NO;
    }
    if (!scan) return YES;
    NSArray<RNVUpload> *captured = [self captureUploads];
    _uploads = _uploads ? [_uploads arrayByAddingObjectsFromArray:captured] : captured;
    _recapture = NO;
    return YES;
}
// NO when parked or failed.
- (BOOL)postRun {
    if (!RNMConnected()) {
        [self reject:@"Ready Metal renderer disconnected"];
        return NO;
    }
    if (_run.length) {
        if (![self uploadsReady] || ![self flushUploads]) return NO;
        RNVOutputs *outputs = _runOutputs;
        if (outputs.writesIndirectly && atomic_load_explicit(&RNVAddressedBuffers, memory_order_relaxed)) {
            RNVVisitBuffers(_resources, ^BOOL(RNVBuffer *buffer) {
                [outputs considerIndirectTarget:buffer];
                return YES;
            });
        }
        // Writes that preceded the satisfied wait, then everything collected.
        if (_collectAgain) {
            _collectAgain = NO;
            RNVTwinCollect();
        }
        if (!RNVTwinFlush()) {
            [self reject:nil];
            return NO;
        }
        uint64_t started = RNPNow();
        const NSUInteger count = _run.length / sizeof(RNMCommand), inlined = _runBlob.length;
        const RNMLocalPiece pieces[2] = {RNVLend(_run), RNVLend(_runBlob)};
        const uint64_t serial = RNMSubmitLent(pieces);
        if (started) RNPRecord(15, started, RNPNow(), count, inlined, serial, serial != 0);
        if (!serial) {
            [self reject:nil];
            return NO;
        }
        NSArray<RNVBuffer *> *written = [outputs targets];
        for (RNVBuffer *buffer in written) {
            if (!buffer->_written) buffer->_written = [RNVEvent new];
            buffer->_writesPosted++;
        }
        _commandQueue->_lastSerial = serial;
        if (RNVCarriedTicket) {
            const uint64_t ticket = RNVCarriedTicket;
            RNVCarriedTicket = 0;
            RNVAfterSerial(_commandQueue, serial, ^{ RNTCompleted(ticket); });
        }
        RNVAfterSerial(_commandQueue, serial, ^{
            [self settle:serial outputs:outputs written:written];
        });
        [self markScheduled];
    }
    for (RNVEventBoundary *point in _runSignals) [point.event post:point.value];
    [_runSignals removeAllObjects];
    _run = _runBlob = nil;
    _runOutputs = nil;
    return YES;
}
// The CPU sees a shared event only after the work before its signal completed.
- (void)announce {
    RNVEventBoundary *point = _announce;
    _announce = nil;
    RNVAfterSerial(_commandQueue, _commandQueue->_lastSerial, ^{
        if (!self->_executionError) [point.event raiseTo:point.value];
    });
    [point.event post:point.value];
}
- (void)advanceAsync {
    const uint64_t cpu = _committedAt ? RNVThreadTime() : 0;
    [self postSegments];
    if (!cpu) return;
    _postCPU += RNVThreadTime() - cpu;
    if (_submissionReleased) RNPRecord(96, _committedAt, RNPNow(), _commitCPU, _postCPU, _encodedBytes, _nextStep);
}
- (void)postSegments {
    while (!self.error) {
        if (_posting) {
            if (![self postRun]) {
                if (!self.error) return; // parked
                break;
            }
            _posting = NO;
            if (_announce) [self announce];
            continue;
        }
        if (_nextStep < _events.count) {
            RNVEventBoundary *point = _events[_nextStep];
            if (!_joined) [self join:point.records bytes:point.blob outputs:point.outputs];
            _joined = YES;
            if (!point.signal) {
                if (![point.event reached:point.value]) {
                    // Signals in hand may be what satisfies it.
                    if (_run.length || _runSignals.count) {
                        _posting = YES;
                        continue;
                    }
                    // The application may wait for scheduling before it
                    // produces the value this buffer waits for.
                    [self markScheduled];
                    [self parkOn:point.event value:point.value ofEvent:YES];
                    return;
                }
                _recapture = _collectAgain = YES;
            } else if ([point.event isKindOfClass:RNVSharedEvent.class]) {
                _announce = point;
                _posting = YES;
            } else {
                if (!_runSignals) _runSignals = [NSMutableArray new];
                [_runSignals addObject:point];
            }
            _joined = NO;
            _nextStep++;
            continue;
        }
        if (_tail) break;
        _tail = YES;
        [self join:self.records bytes:self.blob outputs:self.outputs];
        _posting = YES;
    }
    [self finishPosting];
}
- (void)presentPosted {
    _presentationAttempted = YES;
    id<RNMHostedDrawable> target = self.target;
    if (!RNMPyrowave() || RNMExternalDisplay() ||
        ![target respondsToSelector:@selector(rnmPreparePacketPresentMode:time:)]) {
        // These routes wait in the transport for what they read. The GPU
        // time of this command buffer is not known yet.
        NSString *failure = [target rnmPresentMode:self.presentMode time:self.presentTime gpuSeconds:0];
        if (failure) [self reject:failure];
        return;
    }
    NSString *failure = [target rnmPreparePacketPresentMode:self.presentMode time:self.presentTime];
    if (failure) {
        [self reject:failure];
        return;
    }
    RNVTexture *texture = (id)target.texture;
    const uint64_t posted = RNPNow();
    uint64_t ticket = 0;
    if ([texture isKindOfClass:RNVTexture.class] && texture.pixelFormat == MTLPixelFormatBGRA8Unorm &&
        RNVTwinFlush())
        ticket = RNMPresentAsync(texture.handle, (uint32_t)texture.width, (uint32_t)texture.height);
    if (!ticket) {
        [self reject:@"Ready Metal presentation was refused"];
        [target rnmPacketFailed:@"pyrowave-encode-failed"];
        return;
    }
    _timed = dispatch_group_create();
    dispatch_group_enter(_timed);
    [RNVProgressLock lock];
    RNVPacket *packet = RNVPacketFor(ticket);
    packet->_drawable = target;
    packet->_command = self;
    packet->_mode = self.presentMode;
    packet->_time = self.presentTime;
    packet->_posted = posted;
    RNVDeliverIfComplete(ticket);
    [RNVProgressLock unlock];
}
// Everything this command buffer will ever post is posted. Its queue moves on.
- (void)finishPosting {
    [self markScheduled];
    if (!self.error && self.target) [self presentPosted];
    _run = _runBlob = nil;
    _runOutputs = nil;
    _announce = nil;
    [self retireUploads]; // later commits may freeze these buffers again
    [self releaseSubmission];
    RNVAfterSerial(_commandQueue, _commandQueue->_lastSerial, ^{
        [self finishExecution];
    });
}
// Signal thread of the queue: one posted segment has completed.
- (void)settle:(uint64_t)serial outputs:(RNVOutputs *)outputs written:(NSArray<RNVBuffer *> *)written {
    RNVResult *result = RNVTakeResult(serial);
    NSString *failure = result ? result.failure : @"Ready Metal renderer disconnected";
    _ownSerial = serial;
    _receivedAt = result.received;
    if (failure) {
        if (!_executionError) _executionError = RNVError(failure);
    } else if (!_executionError) {
        if (!result.gpuNS || result.gpuNS > UINT64_MAX - _gpuNanoseconds) _missingGPUTime = YES;
        if (!_missingGPUTime) {
            _gpuNanoseconds += result.gpuNS;
            _lastGPUReceipt = result.time;
        }
        uint64_t started = RNPNow();
        const BOOL needed = outputs.needsReadback, ok = [outputs readBack];
        if (started) RNPRecord(13, started, RNPNow(), needed, ok, 0, 0);
        if (!ok) _executionError = RNVError(nil);
    }
    for (RNVBuffer *buffer in written)
        [buffer->_written raiseTo:atomic_fetch_add(&buffer->_writesRead, 1) + 1];
}
// Signal thread, behind all segments. Handlers run on the other thread.
- (void)finishExecution {
    if (_timed) dispatch_group_leave(_timed);
    const uint64_t received = _receivedAt ?: RNPNow(), serial = _ownSerial;
    dispatch_async(_commandQueue->_completions, ^{
        @autoreleasepool {
            if (!self.error) self.error = self->_executionError;
            if (!self.error && !self->_missingGPUTime && self->_gpuNanoseconds) {
                self.GPUEndTime = self->_lastGPUReceipt;
                self.GPUStartTime = self.GPUEndTime - (double)self->_gpuNanoseconds / 1e9;
            }
            const NSUInteger handlers = self.completed.count;
            [self retire];
            if (received) RNPRecord(29, received, RNPNow(), serial, handlers, 0, 0);
        }
    });
}
- (void)commit {
    if (self.status >= MTLCommandBufferStatusCommitted) return;
    if (self.encoding) [self reject:@"Metal encoder was left open"];
    [self enqueue];
    _epoch = RNVEpoch(_epoch, YES);
    _committedAt = RNPNow();
    const uint64_t cpu = _committedAt ? RNVThreadTime() : 0;
    self.status = MTLCommandBufferStatusCommitted;
    for (NSUInteger i = 0; _heapUses.slots && i <= _heapUses.mask; ++i) {
        const RNVMapSlot *used = &_heapUses.slots[i];
        if (!used->key) continue;
        RNVHeap *heap = (__bridge RNVHeap *)used->key;
        if (atomic_load_explicit(&heap->_generation, memory_order_acquire) != used->value)
            [heap pinStagedIn:_resources after:used->value];
    }
    RNVMapClear(&_heapUses);
    _records = RNVSeal(&_recordBuffer);
    _blob = RNVSeal(&_blobBuffer);
    _async = RNMAsyncSupported();
    if (_async) RNVInstallEvents();
    // Keep ordinary submissions frozen at commit. A leading event wait
    // delays the first snapshot until its producer has signaled.
    if (!self.error) [self prepareUploads];
    // Also before a wait: the CPU is done with what this buffer reads now.
    if (_async) RNVTwinCollect();
    uint64_t queuedAt = RNPNow();
    dispatch_block_t start = ^{
        @autoreleasepool {
            uint64_t scheduledAt = RNPNow();
            if (self->_async) {
                if (queuedAt) RNPRecord(19, queuedAt, scheduledAt, 1, self->_deferred,
                                        self.outputs.needsReadback, !!self.target);
                [self advanceAsync];
                return;
            }
            BOOL deferred = [self canDefer];
            if (queuedAt) RNPRecord(19, queuedAt, scheduledAt, deferred, self->_deferred,
                                    self.outputs.needsReadback, !!self.target);
            if (!deferred)
                while (RNVFlights().count) RNVFinishOldestFlight(NO);
            self.status = MTLCommandBufferStatusScheduled;
            for (MTLCommandBufferHandler handler in self.scheduled)
                handler(self);
            self.scheduled = nil;
            dispatch_group_leave(self.scheduleGroup);
            if (deferred) [self submitFlight];
            else [self advance];
        }
    };
    if (cpu) _commitCPU = RNVThreadTime() - cpu;
    if (_predecessor) dispatch_group_notify(_predecessor, RNVSubmissionQueue(), start);
    else dispatch_async(RNVSubmissionQueue(), start);
    _predecessor = nil;
}
- (void)waitUntilScheduled {
    dispatch_group_wait(self.scheduleGroup, DISPATCH_TIME_FOREVER);
}
- (void)waitUntilCompleted {
    if (!_async && self.status < MTLCommandBufferStatusCompleted && RNMDeferredSupported()) {
        dispatch_async(RNVSubmissionQueue(), ^{
            @autoreleasepool {
                while ([RNVFlights() containsObject:self]) RNVFinishOldestFlight(NO);
            }
        });
    }
    dispatch_group_wait(self.completionGroup, DISPATCH_TIME_FOREVER);
}
@end

static void RNVDeliver(RNVPacket *packet) {
    RNVCommands *command = packet->_command;
    // The GPU time is published by the signal thread, which no handler of the
    // application can hold up, even one that waits for this very drawable.
    dispatch_group_wait(command->_timed, DISPATCH_TIME_FOREVER);
    NSString *failure = packet->_failure ?: command->_executionError.localizedDescription;
    if (failure || !packet->_bytes) {
        [packet->_drawable rnmPacketFailed:failure ?: @"pyrowave-encode-failed"];
    } else {
        [packet->_drawable rnmPresentPacket:packet->_bytes
                                     length:packet->_length
                                       mode:packet->_mode
                                       time:packet->_time
                                 gpuSeconds:command->_missingGPUTime ? 0 : (double)command->_gpuNanoseconds / 1e9
                                     posted:packet->_posted
                                    arrived:packet->_arrived];
    }
    free(packet->_bytes);
}

@implementation RNVQueue
- (instancetype)init {
    if ((self = [super init])) {
        dispatch_queue_attr_t serial =
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _signals = dispatch_queue_create("app.ready.native-metal.signals", serial);
        _completions = dispatch_queue_create("app.ready.native-metal.completions", serial);
        _steps = [NSMutableArray new];
    }
    return self;
}
- (dispatch_group_t)reserve:(dispatch_group_t)completion {
    @synchronized(self){
        dispatch_group_t previous=_tail;
        _tail=completion;
        return previous;
    }
}
- (id<MTLCommandBuffer>)commandBuffer {
    return [[RNVCommands alloc] initWithQueue:self];
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    return [self commandBuffer];
}
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    return [self commandBuffer];
}
- (void)insertDebugCaptureBoundary {
}
@end

@interface RNVDevice : RNVObject <MTLDevice>
@end

@implementation RNVDevice
- (NSString *)name {
    return [NSString stringWithUTF8String:RNMDeviceName()] ?: @"Ready External Vulkan";
}
- (uint64_t)registryID {
    return RNMRegistryID();
}
- (uint64_t)recommendedMaxWorkingSetSize {
    return RNMMemorySize();
}
- (NSUInteger)maxBufferLength {
    return 1ULL << 30;
}
- (MTLSize)maxThreadsPerThreadgroup {
    NSUInteger n = RNMMaxThreads();
    return MTLSizeMake(n, n, MIN(n, 64));
}
- (NSUInteger)currentAllocatedSize {
    return atomic_load_explicit(&RNVResourceBytes, memory_order_relaxed);
}
- (MTLDeviceLocation)location {
    return MTLDeviceLocationExternal;
}
- (NSUInteger)locationNumber {
    return 0;
}
- (uint64_t)maxTransferRate {
    return 0;
}
- (uint64_t)peerGroupID {
    return 0;
}
- (uint32_t)peerCount {
    return 0;
}
- (uint32_t)peerIndex {
    return 0;
}
- (NSUInteger)maxThreadgroupMemoryLength {
    return RNMThreadgroupMemoryLength(0);
}
- (MTLArgumentBuffersTier)argumentBuffersSupport {
    // MTLArgumentBuffersTier starts at zero. Preserve the transport's
    // unavailable sentinel instead of mapping a failed query to tier one.
    return (MTLArgumentBuffersTier)RNMArgumentTier();
}
- (NSUInteger)maxArgumentBufferSamplerCount {
    return RNMArgumentSamplers();
}
- (NSUInteger)maximumConcurrentCompilationTaskCount {
    return 1;
}
- (BOOL)shouldMaximizeConcurrentCompilation {
    return NO;
}
- (void)setShouldMaximizeConcurrentCompilation:(BOOL)value {
}
- (NSArray *)counterSets {
    return @[];
}
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)point {
    return NO;
}
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)n {
    return n == 1;
}
- (BOOL)supportsRenderDynamicLibraries {
    return NO;
}
- (BOOL)supportsFunctionPointers {
    return NO;
}
- (BOOL)supportsFunctionPointersFromRender {
    return NO;
}
- (BOOL)supportsRaytracingFromRender {
    return NO;
}
- (BOOL)supportsPrimitiveMotionBlur {
    return NO;
}
- (BOOL)supports32BitMSAA {
    return NO;
}
- (BOOL)supportsQueryTextureLOD {
    return NO;
}
- (BOOL)supportsPullModelInterpolation {
    return NO;
}
- (BOOL)supportsShaderBarycentricCoordinates {
    return NO;
}
- (BOOL)supportsPlacementSparse {
    return NO;
}
- (BOOL)areProgrammableSamplePositionsSupported {
    return NO;
}
- (BOOL)areRasterOrderGroupsSupported {
    return NO;
}
- (BOOL)areBarycentricCoordsSupported {
    return NO;
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
    RNVTexture *texture = RNVPrepareTexture(d);
    if (!texture || !RNVHeapOptions(texture.resourceOptions)) return (MTLSizeAndAlign){0};
    RNMHeapTexture request = RNVHeapDescription(texture);
    RNMHeapInfo info = {0};
    return RNMHeapTextureSize(&request, &info) ? RNVHeapSizing(info) : (MTLSizeAndAlign){0};
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)n options:(MTLResourceOptions)options {
    RNMHeapInfo info = {0};
    if (!n || n > self.maxBufferLength || !RNVHeapOptions(options) || !RNMHeapBufferSize(n, options, &info) ||
        info.first < n)
        return (MTLSizeAndAlign){0};
    return RNVHeapSizing(info);
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)d {
    RNVHeap *heap = [[RNVHeap alloc] initWithDescriptor:d];
    RNPLHeap(heap.handle, heap.size, heap.resourceOptions);
    return heap;
}
- (id<MTLFence>)newFence {
    RNVFence *fence = [RNVFence new];
    fence.handle = RNMCreateFence();
    return fence.handle ? fence : RNVFail(NULL, nil);
}
- (id<MTLEvent>)newEvent {
    return RNMConnected() ? [RNVEvent new] : nil;
}
- (id<MTLSharedEvent>)newSharedEvent {
    return RNMConnected() ? [RNVSharedEvent new] : nil;
}
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle {
    return RNVFail(NULL, @"Ready cannot import a cross-process Metal shared event");
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)args {
    return nil;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)binding {
    return nil;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d
                                 iosurface:(IOSurfaceRef)surface
                                     plane:(NSUInteger)plane {
    return RNVFail(NULL, @"Ready external GPU cannot import an application IOSurface");
}
- (BOOL)isLowPower {
    return NO;
}
- (BOOL)isRemovable {
    return YES;
}
- (BOOL)isHeadless {
    return YES;
}
- (BOOL)hasUnifiedMemory {
    return NO;
}
- (BOOL)isDepth24Stencil8PixelFormatSupported {
    return NO;
}
- (BOOL)supportsFamily:(MTLGPUFamily)family {
    return NO;
}
- (BOOL)supportsFeatureSet:(MTLFeatureSet)set {
    return NO;
}
- (BOOL)supportsTextureSampleCount:(NSUInteger)n {
    return n == 1;
}
- (BOOL)supportsRaytracing {
    return NO;
}
- (BOOL)supportsDynamicLibraries {
    return NO;
}
- (BOOL)supports32BitFloatFiltering {
    return NO;
}
- (BOOL)supportsBCTextureCompression {
    return RNMSupportsBC();
}
- (MTLReadWriteTextureTier)readWriteTextureSupport {
    return MTLReadWriteTextureTierNone;
}
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    return RNMLinearAlignment(format,false);
}
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format {
    return RNMLinearAlignment(format,true);
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    if (!count || !RNMConnected()) return nil;
    RNVQueue *queue = [RNVQueue new];
    queue.slots = dispatch_semaphore_create(MIN(count, 64));
    return queue;
}
- (id<MTLCommandQueue>)newCommandQueue {
    return [self newCommandQueueWithMaxCommandBufferCount:64];
}
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor
    API_AVAILABLE(macos(15.0)) {
    return [self newCommandQueueWithMaxCommandBufferCount:descriptor.maxCommandBufferCount ?: 64];
}
- (RNVBuffer *)createBuffer:(NSUInteger)length options:(MTLResourceOptions)options {
    if (!length || length > self.maxBufferLength) return RNVFail(NULL, @"Ready Metal requires a 1 B to 1 GiB buffer");
    RNVBuffer *buffer = [RNVBuffer new];
    buffer.resourceOptions = options;
    buffer.length = length;
    if (buffer.storageMode > MTLStorageModePrivate) return RNVFail(NULL, @"Unsupported Metal storage mode");
    buffer.handle = RNMCreateBuffer(length, buffer.storageMode);
    if (buffer.handle) [buffer trackAllocation];
    return buffer.handle ? buffer : RNVFail(NULL, nil);
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    RNVBuffer *buffer = [self createBuffer:length options:options];
    [buffer adoptSharedMemory];
    [buffer list];
    return buffer;
}
- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options {
    if (!bytes) return nil;
    RNVBuffer *buffer = (id)[self newBufferWithLength:length options:options];
    if (!buffer) return nil;
    if (buffer.direct) memcpy(buffer.contents, bytes, length), [buffer forgetContents];
    else if (!RNMWriteBuffer(buffer.handle, 0, bytes, length)) return RNVFail(NULL, nil);
    buffer.deviceInitialized = YES;
    return buffer;
}
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)bytes
                                   length:(NSUInteger)length
                                  options:(MTLResourceOptions)options
                              deallocator:(RNVDeallocator)deallocator {
    if (!bytes || (options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate) return nil;
    // The application's own memory: never the renderer's mapping.
    RNVBuffer *buffer = [self createBuffer:length options:options];
    [buffer useExternalMapping:bytes];
    [buffer list];
    // A nil deallocator means the guest retains ownership of its mapping.
    buffer.releaseMapping = deallocator ?: ^(void *p, NSUInteger n) {
    };
    return buffer;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    RNVTexture *texture = RNVPrepareTexture(descriptor);
    if (!texture) return nil;
    texture.handle =
        texture.legacy
            ? RNMCreateTexture(texture.width, texture.height, texture.pixelFormat, texture.usage, texture.storageMode)
            : RNMCreateTextureEx(texture.width, texture.height, texture.pixelFormat, texture.usage, texture.storageMode,
                                 texture.textureType, texture.mipmapLevelCount,
                                 texture.textureType==MTLTextureType3D ? texture.depth : texture.arrayLength);
    if (texture.handle) [texture trackAllocation];
    return texture.handle ? texture : RNVFail(NULL, nil);
}
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor {
    MTLSamplerDescriptor *d = [descriptor copy];
    if (!d || !d.maxAnisotropy || d.maxAnisotropy > 16 || !isfinite(d.lodMinClamp) || !isfinite(d.lodMaxClamp) ||
        d.lodMinClamp < 0 || d.lodMaxClamp < d.lodMinClamp)
        return RNVFail(NULL, @"Invalid Metal sampler limits");
    if (d.supportArgumentBuffers &&
        (self.argumentBuffersSupport > MTLArgumentBuffersTier2 || !self.maxArgumentBufferSamplerCount))
        return RNVFail(NULL, @"Ready renderer reported no argument-buffer sampler capability");
    if (@available(macOS 26.0, *)) {
        if (d.reductionMode != MTLSamplerReductionModeWeightedAverage || d.lodBias != 0)
            return RNVFail(NULL, @"Ready Metal cannot translate custom sampler reduction or LOD bias");
    }
    RNMSampler sampler = {.minFilter = d.minFilter,
                          .magFilter = d.magFilter,
                          .mipFilter = d.mipFilter,
                          .s = d.sAddressMode,
                          .t = d.tAddressMode,
                          .r = d.rAddressMode,
                          .maxAnisotropy = (uint32_t)d.maxAnisotropy,
                          .normalized = d.normalizedCoordinates,
                          .compare = d.compareFunction,
                          .borderColor = d.borderColor,
                          .lodMinBits = RNVFloat(d.lodMinClamp),
                          .lodMaxBits = RNVFloat(d.lodMaxClamp),
                          .lodAverage = d.lodAverage,
                          .argumentBuffers = d.supportArgumentBuffers};
    return RNVCreateSampler(sampler, d.label) ?: RNVFail(NULL, nil);
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)d {
    if (!d || d.depthCompareFunction > MTLCompareFunctionAlways)
        return RNVFail(NULL, @"Invalid Ready Metal depth comparison");
    RNMCommand command = {RNMSetDepthState, 0, {d.depthCompareFunction, d.depthWriteEnabled}};
    if (!RNVNoStencil(d.frontFaceStencil) || !RNVNoStencil(d.backFaceStencil)) {
        command.op = RNMSetDepthStencil;
        if (!RNVEncodeStencil(d.frontFaceStencil, &command.args[2]) ||
            !RNVEncodeStencil(d.backFaceStencil, &command.args[6]))
            return RNVFail(NULL, @"Invalid Ready Metal stencil descriptor");
    }
    RNVDepthState *state = [RNVDepthState new];
    state.command = command;
    state.label = d.label;
    return state;
}
- (id<MTLLibrary>)newLibraryBytes:(const void *)bytes length:(NSUInteger)size error:(NSError **)error {
    if (!bytes || size < 4 || size > (256ULL << 20) || memcmp(bytes, "MTLB", 4))
        return RNVFail(error, @"Expected a precompiled macOS metallib");
    return [self newLibraryWithHandle:RNMCreateLibrary(bytes, size) error:error];
}
- (id<MTLLibrary>)newLibraryWithHandle:(uint64_t)handle error:(NSError **)error {
    if (!handle) return RNVFail(error, nil);
    RNVLibrary *library = [RNVLibrary new];
    library.handle = handle;
    NSMutableDictionary *functions = [NSMutableDictionary new];
    if (!RNMLibraryFunctions(library.handle, RNVRecordFunction, (__bridge void *)functions)) return RNVFail(error, nil);
    library.functions = [functions copy];
    return library;
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    if (!url.isFileURL) return RNVFail(error, @"Expected a local metallib URL");
    NSData *data = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:error];
    return data ? [self newLibraryBytes:data.bytes length:data.length error:error] : nil;
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)error {
    if (!path.length) return RNVFail(error, @"Missing metallib path");
    return [self newLibraryWithURL:[NSURL fileURLWithPath:path] error:error];
}
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    if (!data || dispatch_data_get_size(data) > (256ULL << 20)) return RNVFail(error, @"Invalid metallib size");
    const void *bytes = NULL;
    size_t size = 0;
    __attribute__((objc_precise_lifetime)) dispatch_data_t map = dispatch_data_create_map(data, &bytes, &size);
    return map ? [self newLibraryBytes:bytes length:size error:error] : RNVFail(error, @"Unable to map metallib");
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) return RNVFail(error, @"default.metallib is missing from the game bundle");
    return [self newLibraryWithURL:url error:error];
}
- (id<MTLLibrary>)newDefaultLibrary {
    return [self newDefaultLibraryWithBundle:NSBundle.mainBundle error:NULL];
}
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    if (!source.length || source.length > (8U << 20))
        return RNVFail(error, @"Expected nonempty Metal source up to 8 MiB");
    if (options.preprocessorMacros.count) return RNVFail(error, @"Metal source macros are unsupported by Ready");
    MTLCompileOptions *defaults = [MTLCompileOptions new];
    MTLCompileOptions *value = options ?: defaults;
    BOOL unsupported =
        value.libraryType != MTLLibraryTypeExecutable || value.installName.length || value.libraries.count ||
        value.preserveInvariance || value.optimizationLevel != defaults.optimizationLevel ||
        value.compileSymbolVisibility != defaults.compileSymbolVisibility || value.allowReferencingUndefinedSymbols ||
        value.maxTotalThreadsPerThreadgroup != defaults.maxTotalThreadsPerThreadgroup ||
        value.languageVersion > UINT32_MAX;
    if (@available(macOS 15.0, *)) {
        unsupported |=
            value.enableLogging || !((value.mathMode == MTLMathModeFast &&
                                      value.mathFloatingPointFunctions == MTLMathFloatingPointFunctionsFast) ||
                                     (value.mathMode == MTLMathModeSafe &&
                                      value.mathFloatingPointFunctions == MTLMathFloatingPointFunctionsPrecise));
    }
    if (@available(macOS 26.0, *)) {
        MTLSize size = value.requiredThreadsPerThreadgroup;
        unsupported |= size.width || size.height || size.depth;
    }
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    if (@available(macOS 27.0, *))
        unsupported |= value.floatingPointConversionRoundingMode != defaults.floatingPointConversionRoundingMode;
#endif
    if (unsupported)
        return RNVFail(error, @"Ready Metal source compilation supports only language version and fast math");
    NSData *utf8 = [source dataUsingEncoding:NSUTF8StringEncoding];
    if (!utf8.length || utf8.length > (8U << 20) || memchr(utf8.bytes, 0, utf8.length))
        return RNVFail(error, @"Invalid UTF-8 Metal source or source exceeds 8 MiB");
    // Inputs remain bytes. Only the renderer service can invoke its compiler.
    uint32_t version = value.languageVersion == defaults.languageVersion ? 0 : (uint32_t)value.languageVersion;
    uint64_t handle = RNMCreateLibraryFromSource(utf8.bytes, utf8.length, version, value.fastMathEnabled);
    return [self newLibraryWithHandle:handle error:error];
}
- (void)newLibraryWithSource:(NSString *)source
                     options:(MTLCompileOptions *)options
           completionHandler:(MTLNewLibraryCompletionHandler)completion {
    NSString *text = [source copy];
    MTLCompileOptions *snapshot = [options copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLLibrary> library = [self newLibraryWithSource:text options:snapshot error:&error];
        completion(library, error);
    });
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function error:(NSError **)error {
    if (![function isKindOfClass:RNVFunction.class] || function.functionType != MTLFunctionTypeKernel)
        return RNVFail(error, @"Expected a Ready Metal kernel");
    RNVComputePipeline *pipeline = [RNVComputePipeline new];
    pipeline.kernel = (id)function;
    pipeline.handle = RNMCreateCompute(pipeline.kernel.sourceHandle, function.name.UTF8String);
    if (!pipeline.handle) return RNVFail(error, nil);
    uint32_t width = 0, limit = 0;
    if (!RNMComputeLimits(pipeline.handle, &width, &limit)) return RNVFail(error, nil);
    pipeline.writeMask = RNMComputeWriteMask(pipeline.handle);
    pipeline.threadExecutionWidth = width ?: RNMSubgroupSize();
    pipeline.maxTotalThreadsPerThreadgroup = limit ?: RNMMaxThreads();
    return pipeline;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                                                           options:(MTLPipelineOption)options
                                                        reflection:
                                                            (MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error {
    if (reflection) *reflection = nil;
    if (options) return RNVFail(error, @"Ready Metal pipeline reflection is unavailable");
    return [self newComputePipelineStateWithFunction:function error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                                                             options:(MTLPipelineOption)options
                                                          reflection:
                                                              (MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error {
    return [self newComputePipelineStateWithFunction:d.computeFunction
                                             options:options
                                          reflection:reflection
                                               error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                                                             error:(NSError **)error {
    if (![d.vertexFunction isKindOfClass:RNVFunction.class] || d.vertexFunction.functionType != MTLFunctionTypeVertex ||
        (d.fragmentFunction && (![d.fragmentFunction isKindOfClass:RNVFunction.class] ||
                                d.fragmentFunction.functionType != MTLFunctionTypeFragment)))
        return RNVFail(error, @"Expected Ready Metal shader functions");
    MTLPixelFormat depth = d.depthAttachmentPixelFormat, stencil = d.stencilAttachmentPixelFormat;
    if (d.rasterSampleCount != 1 || (depth && !RNVDepthFormat(depth)) || (stencil && !RNVStencilFormat(stencil)) ||
        (depth && stencil && depth != stencil) || d.alphaToCoverageEnabled || d.alphaToOneEnabled)
        return RNVFail(error, @"Unsupported Ready Metal depth/stencil formats or raster state");
    RNMRenderTargets targets = {0};
    MTLRenderPipelineColorAttachmentDescriptor *color = d.colorAttachments[0];
    BOOL extended = stencil != MTLPixelFormatInvalid || !color.pixelFormat || !d.rasterizationEnabled;
    BOOL hasTarget = depth || stencil;
    for (unsigned i = 0; i < 8; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
        if (!c.pixelFormat) continue;
        if (!RNVColor(c.pixelFormat) || (c.writeMask & ~MTLColorWriteMaskAll))
            return RNVFail(error, @"Invalid Ready Metal color attachment format or mask");
        hasTarget = YES;
        if (!i) continue;
        extended = YES;
        targets.additional[i - 1] = (RNMColorTarget){
            c.pixelFormat, c.blendingEnabled, c.writeMask, c.sourceRGBBlendFactor, c.destinationRGBBlendFactor,
            c.rgbBlendOperation, c.sourceAlphaBlendFactor, c.destinationAlphaBlendFactor, c.alphaBlendOperation};
    }
    if (!hasTarget && d.rasterizationEnabled) return RNVFail(error, @"Ready Metal requires a render target");
    RNVRenderPipeline *state = [RNVRenderPipeline new];
    state.vertex = (id)d.vertexFunction;
    state.fragment = (id)d.fragmentFunction;
    state.label = d.label;
    RNMRenderOptions options = {.blend = color.blendingEnabled,
                                .writeMask = color.writeMask,
                                .srcRGB = color.sourceRGBBlendFactor,
                                .dstRGB = color.destinationRGBBlendFactor,
                                .rgbOp = color.rgbBlendOperation,
                                .srcAlpha = color.sourceAlphaBlendFactor,
                                .dstAlpha = color.destinationAlphaBlendFactor,
                                .alphaOp = color.alphaBlendOperation};
    BOOL custom = options.blend || options.writeMask != MTLColorWriteMaskAll;
    // The renderer filters the supplied attributes with vertex-stage
    // reflection. Vertex-ID-only shaders still use direct buffer bindings.
    MTLVertexDescriptor *layout = d.vertexDescriptor;
    for (NSUInteger i = 0; layout && i < 31; i++) {
        MTLVertexAttributeDescriptor *attribute = layout.attributes[i];
        if (attribute.format == MTLVertexFormatInvalid) continue;
        if (attribute.bufferIndex >= 31 || attribute.offset > UINT32_MAX || attribute.format > UINT32_MAX)
            return RNVFail(error, @"Invalid Ready Metal vertex attribute");
        NSUInteger index = attribute.bufferIndex;
        MTLVertexBufferLayoutDescriptor *buffer = layout.layouts[index];
        // MTLBufferLayoutStrideDynamic is NSUIntegerMax, not an actual stride.
        // Reserve UINT32_MAX in the portable layout. The binding carries the full value.
        if ((buffer.stride >= UINT32_MAX && buffer.stride != MTLBufferLayoutStrideDynamic) ||
            buffer.stepRate > UINT32_MAX || buffer.stepFunction > UINT32_MAX)
            return RNVFail(error, @"Invalid Ready Metal vertex buffer layout");
        options.attributes[i] = (RNMVertexAttribute){
            .format = (uint32_t)attribute.format, .offset = (uint32_t)attribute.offset, .index = (uint32_t)index};
        options.layouts[index] = (RNMVertexLayout){.stride = (uint32_t)buffer.stride,
                                                   .step = (uint32_t)buffer.stepFunction,
                                                   .rate = (uint32_t)buffer.stepRate};
        custom = YES;
    }
    const char *vertex = state.vertex.name.UTF8String, *fragment = state.fragment.name.UTF8String;
    if (extended) {
        targets.base = options;
        state.handle = RNMCreateRenderTargets(state.vertex.sourceHandle, vertex, state.fragment.sourceHandle, fragment,
                                              color.pixelFormat, depth, stencil, !d.rasterizationEnabled, &targets);
    } else if (custom) {
        state.handle = RNMCreateRenderEx(state.vertex.sourceHandle, vertex, state.fragment.sourceHandle, fragment,
                                         color.pixelFormat, d.depthAttachmentPixelFormat, &options);
    } else {
        state.handle = RNMCreateRender(state.vertex.sourceHandle, vertex, state.fragment.sourceHandle, fragment,
                                       color.pixelFormat, d.depthAttachmentPixelFormat);
    }
    if (!state.handle) return RNVFail(error, nil);
    state.writeMasks = RNMRenderWriteMasks(state.handle);
    return state;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error {
    if (reflection) *reflection = nil;
    if (options) return RNVFail(error, @"Ready Metal pipeline reflection is unavailable");
    return [self newRenderPipelineStateWithDescriptor:d error:error];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completion {
    MTLRenderPipelineDescriptor *copy = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:copy error:&error];
        completion(state, error);
    });
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)completion {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:function error:&error];
        completion(state, error);
    });
}
@end

id<MTLDevice> RNMHostedDevice(void) {
    static RNVDevice *device;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        // In a hosted game the names of these files leave the environment after this.
        (void)RNPNow();
        (void)RNPLActive();
        device = [RNVDevice new];
        // Early: the tracker prefers to start before the game's threads do.
        if (RNMTwinSupported()) RNVTwinStart();
    });
    return device;
}

#pragma clang diagnostic pop
