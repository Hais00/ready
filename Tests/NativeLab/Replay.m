// SPDX-License-Identifier: GPL-3.0-only
// CPU-only capture of the dominant mapped set. Use synthetic data, not game memory.
#import "ReadyNativeMetal.h"
#import <Foundation/Foundation.h>
#include <assert.h>
#include <time.h>

// Internal test interface. Link the same Metal object as the ARM64 lab shim.
@interface RNVBuffer : NSObject
@property uint64_t handle;
@property NSUInteger length;
@property MTLResourceOptions resourceOptions;
@property(readonly) void *contents;
@property(strong) NSMutableData *shadow;
@end
@interface RNVCommands : NSObject
- (instancetype)initWithQueue:(id)queue;
@property(strong) NSMutableSet *resources;
- (NSArray *)captureUploads;
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2)
            return 64;
        int n = atoi(argv[1]);
        if (n < 5 || n > 2000)
            return 64;
        RNVCommands *command = [[RNVCommands alloc] initWithQueue:nil];
        RNVBuffer *items[10];
        for (unsigned i = 0; i < 10; ++i) {
            RNVBuffer *item = [RNVBuffer new];
            item.handle = 5000 + i;
            item.resourceOptions = MTLResourceStorageModeShared;
            item.length = i == 9 ? 128u << 20 : i == 0 ? 30u << 20 : 48u << 10;
            assert(item.contents);
            memset(item.contents, 0x37 + i, item.length);
            [command.resources addObject:item];
            items[i] = item;
        }
        // Keep the CPU pointer across every submission. The initial transfer
        // and full verification are outside the timed interval.
        uint8_t *saved = items[9].contents;
        NSArray *initial = [command captureUploads];
        assert(initial.count == 10);
        for (BOOL (^send)(void) in initial)
            assert(send());
        for (int i = 0; i < n; ++i)
            @autoreleasepool {
                BOOL edit = i % 5 == 4;
                if (edit) {
                    saved[(i * 170003ull) % (128u << 20)] ^= 0x5a;
                    saved[(128u << 20) - 1] ^= 0x81;
                }
                uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                NSArray *pending = [command captureUploads];
                uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                assert(pending.count == (NSUInteger)edit);
                for (BOOL (^send)(void) in pending)
                    assert(send());
                printf("%d,%d,%.6f\n", i, edit, (end - start) / 1e6);
            }
        for (unsigned i = 0; i < 10; ++i) {
            RNVBuffer *item = items[i];
            assert(item.shadow.length == item.length);
            assert(!memcmp(item.contents, item.shadow.bytes, item.length));
        }
    }
    return 0;
}
