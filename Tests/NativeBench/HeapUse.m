// SPDX-License-Identifier: GPL-3.0-only
// CPU-only useHeap recording cost. Use the same public encoder calls as
// the guest, with an in-process test transport and synthetic resource IDs.
#import "ReadyNativeMetal.m"
#include <assert.h>

static uint64_t nextResource = UINT64_C(1) << 40;

static RNVResource *addMember(RNVHeap *heap, NSUInteger slot, BOOL image) {
    RNVResource *resource;
    if (image) {
        RNVTexture *texture = [RNVTexture new];
        texture.textureType = MTLTextureType2D;
        texture.width = texture.height = texture.depth = 1;
        texture.mipmapLevelCount = texture.arrayLength = texture.slices = 1;
        texture.pixelFormat = MTLPixelFormatRGBA8Unorm;
        texture.usage = MTLTextureUsageShaderRead;
        texture.viewSwizzle = MTLTextureSwizzleChannelsDefault;
        resource = texture;
    } else {
        RNVBuffer *buffer = [RNVBuffer new];
        buffer.length = 1;
        resource = buffer;
    }
    resource.handle = nextResource++;
#ifdef RNV_GROUP_TEST
    resource.resourceOptions = heap.resourceOptions;
    if ([resource isKindOfClass:RNVBuffer.class]) {
        // Match normal heap allocation before adoption indexes staged members.
        [(RNVBuffer *)resource adoptSharedMemory];
    }
#endif
    assert(([heap adopt:resource offset:slot allocation:(RNMHeapInfo){slot, 1}]));
    return resource;
}

static id<MTLTexture> addView(id<MTLTexture> parent) {
    id<MTLTexture> view = [parent newTextureViewWithPixelFormat:parent.pixelFormat];
    assert(view);
    return view;
}

static RNVCommands *record(RNVHeap *heap) {
    RNVCommands *command = [[RNVCommands alloc] initWithQueue:nil];
    id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
    [encoder useHeap:heap];
    [encoder endEncoding];
    assert(!command.error);
    return command;
}

static void trial(unsigned images, unsigned views, unsigned buffers, unsigned depth, BOOL growing, unsigned loops) {
    @autoreleasepool {
        MTLHeapDescriptor *d = [MTLHeapDescriptor new];
        d.type = MTLHeapTypeAutomatic;
        d.storageMode = MTLStorageModePrivate;
        d.size = 8192;
        RNVHeap *heap = [[RNVHeap alloc] initWithDescriptor:d];
        assert(heap && depth && depth <= 3 && (!growing || images));
        __attribute__((objc_precise_lifetime)) NSMutableArray *owners = [NSMutableArray new];
        for (unsigned i = 0; i < images; i++) {
            id<MTLTexture> root = (id)addMember(heap, i, YES);
            [owners addObject:root];
            for (unsigned j = 0; j < views; j++) [owners addObject:addView(root)];
        }
        for (unsigned j = 0; j < buffers; j++) [owners addObject:addMember(heap, images + j, NO)];
        RNVCommands *pending[3] = {nil};
        uint64_t start = 0;
        for (unsigned i = 0; i < loops + 8; i++) @autoreleasepool {
            if (i == 8) start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            unsigned slot = i % depth;
            pending[slot] = nil;
            if (growing) [owners addObject:addView(owners[0])];
            pending[slot] = record(heap);
#ifdef RNV_GROUP_TEST
            // The current heap retains private members through its declaration epoch.
            assert(pending[slot].resources.count == 1);
#else
            assert(pending[slot].resources.count == buffers + 1);
#endif
        }
        double us = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / (1000. * loops);
        printf("%u,%u,%u,%u,%u,%u,%.3f\n", images, views, buffers, depth, (unsigned)growing, loops, us);
    }
}

#ifdef RNV_GROUP_TEST
static void leaseLifetime(void) {
    MTLHeapDescriptor *d = [MTLHeapDescriptor new];
    d.type = MTLHeapTypeAutomatic;
    d.storageMode = MTLStorageModeShared;
    d.size = 8192;
    RNVHeap *heap = [[RNVHeap alloc] initWithDescriptor:d];
    __attribute__((objc_precise_lifetime)) NSMutableArray *owners = [NSMutableArray new];
    for (unsigned i = 0; i < 128; i++) [owners addObject:addMember(heap, i, NO)];
    RNVBuffer *member = owners[17];
    __attribute__((objc_precise_lifetime)) RNVCommands *later;
    @autoreleasepool {
        __attribute__((objc_precise_lifetime)) RNVCommands *one = record(heap);
        __attribute__((objc_precise_lifetime)) RNVCommands *two = record(heap);
        assert(one.resources.count == 2 && two.resources.count == 2);
        // The member was unmapped at declaration and is subsequently bound directly as well.
        assert(![one captureUploads].count);
        uint8_t *saved = member.contents;
        assert(saved && !*saved);
        *saved = 42;
        assert([one retainObject:member type:RNVBuffer.class]);
        NSArray<RNVUpload> *updates = [one captureUploads];
        assert(updates.count == 1 && updates[0]());
        assert(![two captureUploads].count);
        *saved = 7;
        updates = [two captureUploads];
        assert(updates.count == 1 && updates[0]());
        [member makeAliasable];
        later = record(heap);
        assert(member.handle);
        one = nil;
        assert(member.handle);
        two = nil;
    }
    assert(!member.handle);
    __block unsigned seen = 0;
    RNVVisitBuffers(later.resources, ^BOOL(RNVBuffer *buffer) {
        assert(buffer != member);
        ++seen;
        return YES;
    });
    assert(seen == 127);
    RNVBuffer *newcomer = (id)addMember(heap, 128, NO);
    [later declareHeapUse:heap];
    ((uint8_t *)newcomer.contents)[0] = 9;
    NSArray<RNVUpload> *updates = [later captureUploads];
    assert(updates.count == 1 && updates[0]());
    [newcomer makeAliasable];
    assert(newcomer.handle);
    later = nil;
    assert(!newcomer.handle);
}
#endif

int main(void) {
#ifdef RNV_GROUP_TEST
    @autoreleasepool { leaseLifetime(); }
#endif
    puts("images,views_per_image,buffers,in_flight,growing,iterations,mean_us");
    for (unsigned n = 0; n < 12; n++) {
        trial(128, 2, 0, 1, NO, 120);
        trial(128, 2, 0, 3, NO, 120);
        trial(512, 2, 0, 1, NO, 80);
        trial(512, 2, 0, 3, NO, 80);
        trial(512, 2, 32, 3, NO, 80);
        trial(512, 2, 32, 3, YES, 80);
        trial(0, 0, 256, 3, NO, 80);
    }
    return 0;
}
