/* SPDX-License-Identifier: GPL-3.0-only
 * This file and unmodified libdrm are compiled for aarch64-linux-gnu.
 * These are ordinary Linux userspace operations, no Ready wire calls. */
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>

#define TEST(expr) do { if (!(expr)) return __LINE__; } while (0)
__attribute__((visibility("default")))
int ready_drm_probe(int data)
{
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    TEST(fd >= 0);
    struct stat s;
    TEST(fstat(fd, &s) == 0 && S_ISCHR(s.st_mode));
    drmVersionPtr version = drmGetVersion(fd);
    TEST(version && version->name_len == 4 && !strcmp(version->name, "vgem"));
    drmFreeVersion(version);
    uint64_t bits = 0;
    TEST(!drmGetCap(fd, DRM_CAP_PRIME, &bits));
    TEST((bits & (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT)) ==
         (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT));
    uint32_t first = 0, second = 0;
    TEST(!drmPrimeFDToHandle(fd, data, &first) && first);
    int prime = -1;
    TEST(!drmPrimeHandleToFD(fd, first, DRM_CLOEXEC | DRM_RDWR, &prime));
    TEST(prime >= 0 && prime != data && prime != fd);
    TEST(!close(data));
    TEST(!drmPrimeFDToHandle(fd, prime, &second) && first == second);
    TEST(!drmCloseBufferHandle(fd, first));
    TEST(drmCloseBufferHandle(fd, first) != 0);
    TEST(!close(fd));
    /* The exported fd survives both the original object and render fd.
     * Open a new render file and use its own GEM handle namespace. */
    fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    TEST(fd >= 0 && !drmPrimeFDToHandle(fd, prime, &second) && second);
    TEST(!close(prime));
    TEST(!drmCloseBufferHandle(fd, second));
    TEST(!close(fd));
    return 0;
}
