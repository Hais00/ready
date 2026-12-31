// SPDX-License-Identifier: GPL-3.0-only
// Build with clang -O2 Tests/NativeBench/ProfileTests.c -o "$scratch/profile"
#define RNP_COMPONENT "host"
#include "../../NativeEmbedding/ReadyNativeProfile.h"
#include <assert.h>

int main(void)
{
    char *dir = getenv("READY_NATIVE_PROFILE_DIR");
    if (!dir) {
        assert(!RNPNow());
        return 0;
    }
    uint64_t first = RNPNow();
    assert(first);
    RNPRecord(1, first, first + 200, 1, 8192, first + 50, 3);
    int fd = openat(rnpDir, "pause", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    assert(fd >= 0);
    close(fd);
    usleep(120000);
    assert(!RNPNow());
    RNPRecord(1, 0, RNPClock(), 2, 8192, 0, 3);
    assert(unlinkat(rnpDir, "pause", 0) == 0);
    usleep(120000);
    uint64_t second = RNPNow();
    assert(second > first);
    RNPRecord(1, second, second + 200, 3, 4096, second + 40, 3);
    RNPRecord(10, first, first + 50000, 25, 10, 524288, 2);
    RNPRecord(10, first + 25000, first + 75000, 30, 20, 1048576, 1);
    RNPRecord(20, first, first + 300, 12, 88, 2, 70);
    return 0;
}
