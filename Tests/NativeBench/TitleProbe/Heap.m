// SPDX-License-Identifier: GPL-3.0-only
// The scene of ../Heap.m as a title, with the parts that the scene leaves to Ready's device:
// aliases inside one heap and pages of mapped memory written by the CPU and the GPU in turn.
#define main heapScene
#include "../Heap.m"
#undef main
#include "Title.h"

int main(int argc, char **argv) {
    // --card adds what the Mac's own GPU answers otherwise: heaps with the sizes of a card's images, and a
    // command buffer that counts as scheduled while it waits for an event.
    const BOOL card = argc == 2 && !strcmp(argv[1], "--card");
    if (argc != 1 + card) return 64;
    setbuf(stdout, NULL);
    titleStarted("heap");
    const int status = runScene(heapScene, NULL, 1, argv);
    if (status) return titleEnded("heap", status);
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSURL *file = [NSBundle.mainBundle URLForResource:@"Heap" withExtension:@"metallib"];
        id<MTLLibrary> library = file ? [device newLibraryWithURL:file error:nil] : nil;
        require(queue && library, "queue and library");
        recordedAliases(device, queue, NO);
        if (card) {
            recordedAliases(device, queue, YES);
            frameHeaps(device, queue);
        }
        mappedUpdates(device, queue, library, YES);
        mappedUpdates(device, queue, library, NO);
    }
    return titleEnded("heap", 0);
}
