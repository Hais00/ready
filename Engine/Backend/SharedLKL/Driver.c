/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The Linux userspace driver sees local fd and GEM numbers. Keep the
 * associated Linux objects and the entire DRM namespace in the owner. */
#include "Driver.h"
#include "LinuxDRM.h"
#include "Version.h"
#include <lkl_host.h>
#include <lkl/linux/fcntl.h>
#include <lkl/linux/stat.h>

typedef struct RKGem {
    uint64_t id;
    unsigned handle;
    struct RKPage *page;
    struct RKGem *next;
} RKGem;

typedef struct RKFile {
    uint64_t id;
    int fd;
    struct RKPage *page; /* only PRIME files have a page */
    RKGem *gems;         /* only render files have a GEM namespace */
    struct RKFile *next;
} RKFile;

static RKFile **find_file(RKWorker *w, uint64_t id)
{
    RKFile **p = &w->files;
    while (*p && (*p)->id != id) p = &(*p)->next;
    return p;
}

static RKGem **find_gem(RKFile *file, uint64_t id)
{
    RKGem **p = &file->gems;
    while (*p && (*p)->id != id) p = &(*p)->next;
    return p;
}

static int file_insert(RKWorker *w, Reply *reply, int fd, struct RKPage *page)
{
    if (fd < 0) return fd;
    RKFile *f = calloc(1, sizeof(*f));
    if (!f) { (void)lkl_sys_close(fd); return -LKL_ENOMEM; }
    f->fd = fd;
    if (page) f->page = rk_retain_page(page);
    do { f->id = token(); } while (*find_file(w, f->id));
    f->next = w->files;
    w->files = f;
    reply->token = f->id;
    return 0;
}

static int gem_close(RKFile *f, RKGem **cursor)
{
    RKGem *g = *cursor;
    *cursor = g->next;
    int status = rk_drop_gem(f->fd, g->handle);
    if (!status) status = rk_release_page(g->page);
    free(g);
    return status;
}

static int file_close(RKFile **cursor)
{
    RKFile *f = *cursor;
    *cursor = f->next;
    int status = 0;
    while (f->gems) if (gem_close(f, &f->gems)) status = -LKL_EIO;
    if (lkl_sys_close(f->fd)) status = -LKL_EIO;
    if (!status) status = rk_release_page(f->page);
    free(f);
    return status;
}

int rk_driver_close(RKWorker *w)
{
    int status = 0;
    while (w->files) if (file_close(&w->files)) status = -LKL_EIO;
    return status;
}

static int prime_import(RKWorker *w, RKFile *f, uint64_t id, RKBuffer *allowed, Reply *out)
{
    int fd;
    struct RKPage *page;
    if (allowed) {
        fd = allowed->dma;
        page = allowed->backing;
    } else {
        RKFile *source = *find_file(w, id);
        if (!source || !source->page) return -LKL_EBADF;
        fd = source->fd;
        page = source->page;
    }
    unsigned handle = 0;
    int rc = rk_import_prime(f->fd, fd, &handle);
    if (rc) return rc;
    /* DRM returns the same GEM handle on a repeated import of the same
     * object on one open file. It must only be closed once. */
    for (RKGem *g = f->gems; g; g = g->next) {
        if (g->handle == handle) {
            if (page != g->page) return -LKL_EIO;
            out->token = g->id;
            return 0;
        }
    }
    RKGem *g = calloc(1, sizeof(*g));
    if (!g) { (void)rk_drop_gem(f->fd, handle); return -LKL_ENOMEM; }
    do { g->id = token(); } while (*find_gem(f, g->id));
    g->handle = handle;
    g->page = rk_retain_page(page);
    g->next = f->gems;
    f->gems = g;
    out->token = g->id;
    return 0;
}

int rk_driver_call(RKWorker *w, const Request *r, Reply *out, RKBuffer *allowed)
{
    /* Here the two auxiliary words identify an object and its flags.
     * None of these operations take a client-supplied memory offset. */
    if (r->op != RK_PRIME_EXPORT && r->length) return -LKL_EINVAL;
    if (r->op != RK_PRIME_IMPORT && r->op != RK_PRIME_EXPORT && r->op != RK_GEM_CLOSE && r->offset)
        return -LKL_EINVAL;
    if (r->op == RK_DRM_OPEN) {
        if (r->resource != RENDER) return -LKL_EACCES;
        int fd = (int)lkl_sys_open("/dev/dri/renderD128", LKL_O_RDWR | LKL_O_CLOEXEC, 0);
        if (fd < 0) return fd;
        int status = rk_is_vgem(fd);
        if (status) { (void)lkl_sys_close(fd); return status; }
        return file_insert(w, out, fd, NULL);
    }
    RKFile **file = find_file(w, r->resource);
    RKFile *f = *file;
    if (!f) return -LKL_EBADF;
    if (r->op == RK_FILE_CLOSE) return file_close(file);
    if (r->op == RK_DRM_STAT) {
        struct lkl_stat st = {0};
        int rc = (int)lkl_sys_fstat(f->fd, &st);
        if (!rc) memcpy(w->stage, &st, sizeof(st));
        return rc;
    }
    if (f->page) return -LKL_ENOTTY;
    if (r->op == RK_DRM_VERSION) {
        struct rk_version info = {0};
        int rc = rk_get_version(f->fd, &info);
        if (!rc) memcpy(w->stage, &info, sizeof(info));
        return rc;
    }
    if (r->op == RK_DRM_CAP_PRIME) {
        unsigned long long bits = 0;
        int rc = rk_get_prime_cap(f->fd, &bits);
        if (!rc) out->token = bits;
        return rc;
    }
    if (r->op == RK_PRIME_IMPORT) return prime_import(w, f, r->offset, allowed, out);
    RKGem **gem = find_gem(f, r->offset);
    if (!*gem) return -LKL_ENOENT;
    if (r->op == RK_GEM_CLOSE) return gem_close(f, gem);
    if (r->op != RK_PRIME_EXPORT || r->length > UINT_MAX) return -LKL_EINVAL;
    int prime = rk_export_prime(f->fd, (*gem)->handle, (unsigned)r->length);
    return file_insert(w, out, prime, (*gem)->page);
}
