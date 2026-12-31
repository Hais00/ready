/* SPDX-License-Identifier: GPL-3.0-only */
/* Exercise dynamic resolution including transitive dependencies on x86-64.
 * The probe has no store state and opens no device, display or connection. */
#include <dlfcn.h>
#include <stdio.h>

int main(void)
{
    static const char *const libraries[] = {
        "libatomic.so.1", "libcurl.so.4", "libdbus-1.so.3", "libelf.so.1", "libunwind.so.8", "libX11.so.6"
    };
    unsigned loaded = 0;
    for (unsigned i = 0; i < sizeof(libraries) / sizeof(*libraries); ++i) {
        void *module = dlopen(libraries[i], RTLD_NOW | RTLD_LOCAL);
        if (!module) {
            fprintf(stderr, "READY_LINUX_CLIENT missing=%s error=%.180s\n", libraries[i], dlerror());
            return 1;
        }
        ++loaded;
        if (dlclose(module)) return 2;
    }
    printf("READY_LINUX_CLIENT libraries=%u\n", loaded);
    return 0;
}
