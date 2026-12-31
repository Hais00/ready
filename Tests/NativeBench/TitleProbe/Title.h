// SPDX-License-Identifier: GPL-3.0-only
// What the test titles share. Ordinary Metal programs: they ask the system for the default device.
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// The scenes load their library from the folder of argv[0]. In an app it is a resource.
static inline int runScene(int (*scene)(int, char **), const char *option, int argc, char **argv) {
    char place[PATH_MAX];
    char *arguments[32] = {place};
    int count = 1;
    if (argc > 28 || snprintf(place, sizeof place, "%s/scene", NSBundle.mainBundle.resourcePath.fileSystemRepresentation) >=
                         (int)sizeof place) return 64;
    if (option) arguments[count++] = (char *)option;
    for (int i = 1; i < argc; ++i) arguments[count++] = argv[i];
    return scene(count, arguments);
}

// One line that says which process and which device, for whoever compares it with other sources.
static inline void titleStarted(const char *name) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        printf("title=%s pid=%d device=%s\n", name, getpid(), device.name.UTF8String ?: "none");
        fflush(stdout);
    }
}

static inline int titleEnded(const char *name, int status) {
    printf("title=%s pid=%d status=%d\n", name, getpid(), status);
    fflush(NULL);
    return status;
}
