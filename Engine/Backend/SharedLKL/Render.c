/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Isolated Linux file tables and real PRIME transfers in one LKL. No PCI
 * access, physical driver dispatch or client-chosen device or address. */
#include "Render.h"
#include "LinuxDRM.h"
#include "LabDMA.h"
#include "Task.h"
#include "lab_dma.h"
#include <lkl_host.h>
#include <lkl/linux/fcntl.h>
#include <lkl/linux/mman.h>
#include <lkl/linux/sched.h>
#include <lkl/asm-generic/errno.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

/* Same LKL UAPI and layout as ready_linux_gpu.c. Only a fixed-size
 * synthetic user VMA is faulted in. The owner never exports its address. */
#define RK_USER_FAULT (-0x4c4b46)
#define RK_USER_BEGIN UINT64_C(0x7000000000)
#define RK_USER_END   UINT64_C(0x7080000000)
static _Thread_local RKRender *current_worker;
static _Thread_local struct rk_lab_note *pending;

struct RKPage {
    struct rk_lab_note note;
    void *lease;
    uint8_t *hold;
    atomic_uint references;
    pthread_mutex_t publication;
    bool valid;
};

struct rk_lab_note *rk_lab_pending(void)
{
    return pending;
}

int rk_kernel_ioctl(int fd, unsigned int command, void *local)
{
    if (!current_worker || fd < 0 || !local) return -LKL_EINVAL;
    ++current_worker->ioctls;
    return (int)lkl_sys_ioctl(fd, command, (uintptr_t)local);
}

static int close_fd_local(int *fd)
{
    if (*fd < 0) return 0;
    int result = (int)lkl_sys_close(*fd);
    *fd = -1;
    return result;
}

int rk_open(RKRender *w)
{
    if (!w || current_worker) return -LKL_EINVAL;
    *w = (RKRender){.render = -1, .exporter = -1};
    /* Only the first syscall in a fresh host TLS slot can choose a
     * thread-group leader. All three clone flags matter in LKL. */
    int result = rk_enter_task(&w->pid, &w->uid);
    if (result) return result;
    current_worker = w;
    w->render = (int)lkl_sys_open("/dev/dri/renderD128", LKL_O_RDWR | LKL_O_CLOEXEC, 0);
    if (w->render < 0) result = w->render;
    else result = rk_is_vgem(w->render);
    if (!result) {
        w->exporter = (int)lkl_sys_open("/dev/udmabuf", LKL_O_RDWR | LKL_O_CLOEXEC, 0);
        if (w->exporter < 0) result = w->exporter;
    }
    if (result) (void)rk_close(w);
    return result;
}

int rk_close(RKRender *w)
{
    if (!w || w != current_worker) return -LKL_EPERM;
    int result = close_fd_local(&w->exporter);
    int status = close_fd_local(&w->render);
    current_worker = NULL;
    if (result || status) return result ? result : status;
    return w->created + w->imported == w->releases ? 0 : -LKL_EBUSY;
}

static RKBuffer empty(void)
{
    return (RKBuffer){.storage = -1, .dma = -1, .event = -1, .sync = -1};
}

static int reserve_page(RKRender *w, RKBuffer *b)
{
    /* A separate user mapping survives the producer closing its own
     * descriptor. Never give either this alias or its key to a client. */
    struct RKPage *owner = calloc(1, sizeof(*owner));
    if (!owner) return -LKL_ENOMEM;
    if (pthread_mutex_init(&owner->publication, NULL)) { free(owner); return -LKL_ENOMEM; }
    b->backing = owner;
    atomic_init(&owner->references, 1);
    long v = lkl_sys_mmap_pgoff(0, RK_PAGE, LKL_PROT_READ,
                                LKL_MAP_SHARED | LKL_MAP_POPULATE, b->storage, 1);
    if (v < 0) return (int)v;
    owner->hold = (uint8_t *)v;
    if ((uint64_t)v < RK_USER_BEGIN || (uint64_t)v > RK_USER_END - RK_PAGE ||
        (v & (RK_PAGE - 1))) return -LKL_EFAULT;
    long args[6] = {v, 0};
    int status = (int)lkl_syscall(RK_USER_FAULT, args);
    if (status < 0) return status;
    owner->lease = lab_dma_map((unsigned)w->pid, owner->hold, RK_PAGE);
    owner->note.key = lab_dma_key(owner->lease);
    return owner->note.key ? 0 : -LKL_ENOSPC;
}

struct RKPage *rk_retain_page(struct RKPage *owner)
{
    atomic_fetch_add_explicit(&owner->references, 1, memory_order_relaxed);
    return owner;
}

int rk_release_page(struct RKPage *owner)
{
    if (!owner || atomic_fetch_sub_explicit(&owner->references, 1, memory_order_acq_rel) != 1)
        return 0;
    if (__atomic_load_n(&owner->note.state, __ATOMIC_ACQUIRE) == 1) return -LKL_EBUSY;
    if (owner->lease) lab_dma_drop(owner->lease);
    int status = owner->hold ? (int)lkl_sys_munmap((uintptr_t)owner->hold, RK_PAGE) : 0;
    pthread_mutex_destroy(&owner->publication);
    free(owner);
    return status;
}

static int discard(RKRender *w, RKBuffer *b)
{
    int error = 0;
    if (b->cpu_write && rk_cpu_access(b->dma, 1, 1)) error = -LKL_EIO;
    /* A failed writer must unblock readers, without publishing data. */
    if (b->writer) (void)rk_signal_write(w->render, b->writer);
    if (b->mapping && lkl_sys_munmap((uintptr_t)b->mapping, RK_PAGE)) error = -LKL_EFAULT;
    if (b->handle && rk_drop_gem(w->render, b->handle)) error = -LKL_EIO;
    if (close_fd_local(&b->sync)) error = -LKL_EIO;
    if (close_fd_local(&b->event)) error = -LKL_EIO;
    if (close_fd_local(&b->dma)) error = -LKL_EIO;
    if (close_fd_local(&b->storage)) error = -LKL_EIO;
    if (!error) error = rk_release_page(b->backing);
    *b = empty();
    return error;
}

int rk_release(RKRender *w, RKBuffer *b)
{
    if (!w || w != current_worker || !b || !b->mapping) return -LKL_EINVAL;
    int result = discard(w, b);
    if (!result) ++w->releases;
    return result;
}

static int map_prime(RKRender *w, RKBuffer *b)
{
    int status = rk_import_prime(w->render, b->dma, &b->handle);
    if (status || !b->handle) return status ? status : -LKL_EINVAL;
    /* This VMA belongs to the owner. The receiving task gets only a
     * read-only view. No Linux RAM pages are mapped into a Darwin child. */
    long v = lkl_sys_mmap_pgoff(0, RK_PAGE, LKL_PROT_READ | (b->writable ? LKL_PROT_WRITE : 0),
                                LKL_MAP_SHARED | LKL_MAP_POPULATE, b->dma, 0);
    if (v < 0) return (int)v;
    b->mapping = (uint8_t *)v;
    if ((uint64_t)v < RK_USER_BEGIN || (uint64_t)v > RK_USER_END - RK_PAGE ||
        (v & (RK_PAGE - 1))) return -LKL_EFAULT;
    long args[6] = {v, b->writable};
    status = (int)lkl_syscall(RK_USER_FAULT, args);
    return status < 0 ? status : 0;
}

static int allocate(RKRender *w, RKBuffer *b)
{
    b->writable = true;
    b->storage = (int)lkl_sys_memfd_create("ready-render", rk_memfd_flags());
    if (b->storage < 0) return b->storage;
    /* Export exactly the middle page. Leave both guards outside the
     * dma-buf. The seals guarantee a stable size for all importers. */
    int rc = (int)lkl_sys_ftruncate(b->storage, 3 * RK_PAGE);
    if (rc) return rc;
    const unsigned seals = LKL_F_SEAL_GROW | LKL_F_SEAL_SHRINK | LKL_F_SEAL_SEAL;
    rc = (int)lkl_sys_fcntl(b->storage, LKL_F_ADD_SEALS, seals);
    if (rc) return rc;
    if (lkl_sys_fcntl(b->storage, LKL_F_GET_SEALS, 0) != seals ||
        lkl_sys_ftruncate(b->storage, RK_PAGE) != -LKL_EPERM) return -LKL_EIO;
    rc = reserve_page(w, b);
    if (rc) return rc;
    b->dma = rk_export_page(w->exporter, b->storage, RK_PAGE, RK_PAGE);
    if (b->dma < 0) return b->dma;
    b->event = (int)lkl_sys_eventfd2(0, LKL_O_CLOEXEC | LKL_O_NONBLOCK);
    if (b->event < 0) return b->event;
    return map_prime(w, b);
}

int rk_create(RKRender *w, RKBuffer *b)
{
    if (!w || w != current_worker || !b) return -LKL_EINVAL;
    *b = empty();
    int status = allocate(w, b);
    if (status) (void)discard(w, b);
    else ++w->created;
    return status;
}

static int wait_fd(RKRender *w, int fd, unsigned ms)
{
    if (!w || w != current_worker || fd < 0 || ms > RK_WAIT_MS) return -LKL_EINVAL;
    struct lkl_pollfd item = {fd, LKL_POLLIN, 0};
    ++w->waits;
    int count = (int)lkl_sys_poll(&item, 1, ms);
    if (count < 0) return count;
    if (!count) { ++w->timeouts; return -LKL_ETIMEDOUT; }
    return item.revents == LKL_POLLIN ? 0 : -LKL_EIO;
}

static int begin_access(RKBuffer *b, bool write)
{
    if (!b->backing || pending) return -LKL_EINVAL;
    pending = &b->backing->note;
    int rc = rk_cpu_access(b->dma, write, 0);
    pending = NULL;
    if (rc) return rc;
    if (__atomic_load_n(&b->backing->note.state, __ATOMIC_ACQUIRE) != 1) {
        (void)rk_cpu_access(b->dma, write, 1);
        return -LKL_EIO;
    }
    return 0;
}

int rk_begin_write(RKRender *w, RKBuffer *b)
{
    if (!w || w != current_worker || !b || !b->writable || b->writer || b->cpu_write || b->sync >= 0)
        return -LKL_EINVAL;
    /* DMA_BUF_IOCTL_SYNC START waits for prior writers. Attaching our
     * new writer fence first would wait on the very work being begun. */
    int status = begin_access(b, true);
    if (status) return status;
    b->cpu_write = true;
    status = rk_reserve_write(w->render, b->handle, &b->writer);
    if (status) return status;
    b->sync = rk_export_sync(b->dma);
    if (b->sync < 0) return b->sync;
    return rk_sync_status(b->sync) == 0 ? 0 : -LKL_EIO;
}

int rk_import(RKRender *w, const RKRender *src, const RKBuffer *grant, RKBuffer *b)
{
    /* The owner pins an explicit grant under its session lock while it
     * resolves the source. Never accept a Linux PID or fd from a client.
     * Both tasks and all descriptors in this function belong to LKL. */
    if (!w || w != current_worker || !src || !grant || !b ||
        src->pid == w->pid || src->uid != w->uid || !grant->writer ||
        grant->dma < 0 || grant->event < 0 || grant->sync < 0) return -LKL_EPERM;
    *b = empty();
    if (!grant->backing) return -LKL_EINVAL;
    int process = (int)lkl_sys_pidfd_open(src->pid, 0);
    if (process < 0) return process;
    b->backing = rk_retain_page(grant->backing);
    b->dma = (int)lkl_sys_pidfd_getfd(process, grant->dma, 0);
    b->event = (int)lkl_sys_pidfd_getfd(process, grant->event, 0);
    int status = close_fd_local(&process);
    if (b->dma < 0 || b->event < 0) status = b->dma < 0 ? b->dma : b->event;
    if (!status) status = map_prime(w, b);
    if (!status && b->mapping == grant->mapping) status = -LKL_EFAULT;
    if (!status) {
        b->sync = rk_export_sync(b->dma);
        if (b->sync < 0) status = b->sync;
    }
    if (status) (void)discard(w, b);
    else ++w->imported;
    return status;
}

int rk_signal(RKRender *w, RKBuffer *b)
{
    if (!w || w != current_worker || !b || !b->writer || b->sync < 0 || !b->filled || b->cpu_write)
        return -LKL_EINVAL;
    /* VGEM can signal on timeout or close. Only the producer's confirmed
     * signal may publish a result. Serialize that decision for this
     * one explicit handoff, never the wait or the command stream. */
    pthread_mutex_lock(&b->backing->publication);
    int status = rk_signal_write(w->render, b->writer);
    if (!status) {
        b->writer = 0;
        b->backing->valid = true;
    }
    pthread_mutex_unlock(&b->backing->publication);
    return status;
}

int rk_wait_sync(RKRender *w, const RKBuffer *b, unsigned ms)
{
    if (!b) return -LKL_EINVAL;
    int rc = wait_fd(w, b->sync, ms);
    if (rc) return rc;
    if (rk_sync_status(b->sync) != 1) return -LKL_EIO;
    pthread_mutex_lock(&b->backing->publication);
    bool valid = b->backing->valid;
    pthread_mutex_unlock(&b->backing->publication);
    return valid ? 0 : -LKL_ECANCELED;
}

int rk_post_event(RKBuffer *b)
{
    if (!current_worker || !b || b->writable || b->posted) return -LKL_EPERM;
    uint64_t value = 1;
    if (lkl_sys_write(b->event, (char *)&value, sizeof(value)) != sizeof(value)) return -LKL_EIO;
    b->posted = true;
    return 0;
}

int rk_wait_event(RKRender *w, const RKBuffer *b, unsigned ms)
{
    if (!b || !b->writable) return -LKL_EPERM;
    int rc = wait_fd(w, b->event, ms);
    if (rc) return rc;
    uint64_t value = 0;
    return lkl_sys_read(b->event, (char *)&value, sizeof(value)) == sizeof(value) && value == 1
        ? 0 : -LKL_EIO;
}

int rk_copy(RKRender *w, RKBuffer *b, size_t offset, void *local, size_t count, bool write)
{
    if (!w || w != current_worker || !b || !b->mapping || !local || !count ||
        offset > RK_PAGE || count > RK_PAGE - offset) return -LKL_EINVAL;
    if (write) {
        if (!b->writable || !b->writer || !b->cpu_write || b->filled) return -LKL_EACCES;
        memcpy(b->mapping + offset, local, count);
    } else {
        if (b->sync < 0 || rk_wait_sync(w, b, 0)) return -LKL_EACCES;
        int rc = begin_access(b, false);
        if (rc) return rc;
        memcpy(local, b->mapping + offset, count);
    }
    w->copied += count;
    int rc = rk_cpu_access(b->dma, write, 1);
    if (write && !rc) { b->cpu_write = false; b->filled = true; }
    return rc;
}

int rk_check_backing(const RKBuffer *b, size_t offset, const void *local, size_t count)
{
    if (!current_worker || !b || b->storage < 0 || !local || !count ||
        offset > RK_PAGE || count > RK_PAGE - offset) return -LKL_EINVAL;
    /* Check the file through the Linux VFS, independently of the PFN
     * mapping. Both guard pages and the unmodified bytes must be zero. */
    unsigned char chunk[1024];
    for (size_t pos = 0; pos < RK_PAGE * 3; pos += sizeof(chunk)) {
        if (lkl_sys_pread64(b->storage, (char *)chunk, sizeof(chunk), pos) != sizeof(chunk))
            return -LKL_EIO;
        for (size_t i = 0; i < sizeof(chunk); ++i) {
            const size_t j = pos + i - RK_PAGE - offset;
            const unsigned char expected = j < count ? ((const unsigned char *)local)[j] : 0;
            if (chunk[i] != expected) return -LKL_EIO;
        }
    }
    return 0;
}
