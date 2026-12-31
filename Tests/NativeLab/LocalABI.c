// SPDX-License-Identifier: GPL-3.0-only
// Read-only diagnostic. Run as the main entry of the exact signed process being checked.
#if !defined(__APPLE__) || !defined(__arm64__)
#error LocalABI requires macOS arm64
#endif

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <unistd.h>

typedef bool (*X18Query)(void);

struct Probe {
    X18Query query;
    bool enabled;
};

static void *read_worker(void *arg)
{
    struct Probe *worker = arg;
    worker->enabled = worker->query();
    return NULL;
}

int main(void)
{
    const int page_size = getpagesize();
    printf("pointer_bytes=%zu logical_page_bytes=%d\n", sizeof(void *), page_size);
    X18Query query = (X18Query)dlsym(RTLD_DEFAULT, "os_custom_x18_abi_enabled");
    if (!query) {
        puts("x18_query=unavailable abi=unknown");
        return 2;
    }

    const bool current = query();
    struct Probe worker = { .query = query };
    pthread_t thread;
    if (pthread_create(&thread, NULL, read_worker, &worker) != 0 ||
        pthread_join(thread, NULL) != 0) {
        printf("x18_query=available current=%d worker=unknown abi=unknown\n", current);
        return 2;
    }
    const char *classification =
        current && worker.enabled ? "legacy-compatible" :
        !current && !worker.enabled ? "regular" : "mixed";
    const bool compatible = sizeof(void *) == 8 && page_size == 16384 &&
                            current && worker.enabled;
    printf("x18_query=available current=%d worker=%d abi=%s ready_compatible=%d\n",
           current, worker.enabled, classification, compatible);
    return compatible ? 0 : 1;
}
