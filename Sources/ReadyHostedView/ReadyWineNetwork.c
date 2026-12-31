// SPDX-License-Identifier: GPL-3.0-only
#define __APPLE_USE_RFC_3542 1
#include "../../Engine/Host/ReadyWineNetworkSocket.h"
#include "ReadyWineNetwork.h"

ReadyWineNetworkPage *ReadyWineNetworkCreate(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return NULL;
    ReadyWineNetworkPage *page = MAP_FAILED;
    if (ftruncate(fd, sizeof(*page)) == 0)
        page = mmap(NULL, sizeof(*page), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int error = errno;
    close(fd);
    if (page == MAP_FAILED) {
        unlink(path);
        errno = error;
        return NULL;
    }
    page->version = READY_WINE_NETWORK_VERSION;
    atomic_init(&page->index, READY_WINE_NETWORK_AUTO);
    return page;
}

void ReadyWineNetworkSetInterface(ReadyWineNetworkPage *page, uint32_t index)
{
    atomic_store_explicit(&page->index, index, memory_order_release);
}

void ReadyWineNetworkClose(ReadyWineNetworkPage *page)
{
    munmap(page, sizeof(*page));
}
