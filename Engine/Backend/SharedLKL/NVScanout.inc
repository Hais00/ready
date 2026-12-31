/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * A client's requests for the monitor. It names one of its own video memory
 * objects and how the image lies in it. The session looks the name up in the
 * client's roots and checks the size it recorded itself at the allocation, so
 * no image can reach past the client's memory. RM exports the object to a new
 * file of the client's Linux task, and only the monitor's thread reads that.
 *
 * The library may also ask for the images of the game in front. It gets a file of
 * its own with that one object in it. The kernel driver makes the object's second
 * name in the library's root, the only RM call with another client's memory. A
 * recorder asks the same way for the images that were on the plane, and the library
 * for the pictures that a program shows to it alone (Pages.h). */
#include "Pages.h"
#include <mach/mach_vm.h>

static int scanout_open(Session *s)
{
    uint64_t nonce;
    memcpy(&nonce, s->worker->stage, sizeof(nonce));
    if (!s->worker->scanout) { rk_grants_flush(s->worker->grants); return -LKL_EACCES; }
    int rc = 0;
    if (!s->lease) {
        mach_vm_address_t page = 0;
        if (mach_vm_allocate(mach_task_self(), &page, RK_SCANOUT_PAGE, VM_FLAGS_ANYWHERE)) rc = -LKL_ENOMEM;
        s->scanout_page = (RKScanoutPage *)page;
        if (!rc && !(s->lease = rk_scanout_join(s->worker->scanout, s->worker->scanout_rank, s->scanout_page))) rc = -LKL_EBUSY;
    }
    if (!rc && nonce && rk_memory_lend((uintptr_t)s->scanout_page, RK_SCANOUT_PAGE, s->worker->grants, &s->worker->peer,
                                       nonce, false)) rc = -LKL_EACCES;
    if (rc) rk_grants_flush(s->worker->grants);
    ReadyScanoutMode mode;
    if (!rc) rc = rk_scanout_mode(s->lease, &mode);
    if (!rc || rc == -LKL_ENODEV) memcpy(s->worker->stage, &mode, sizeof(mode));
    return rc;
}

static int export_memory(Session *s, RmClient *root, RmChild *device, RmChild *memory)
{
    int fd = (int)lkl_sys_open(rk_path(CONTROL), LKL_O_RDWR | LKL_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    File *owner = s->files; /* the file this RM root was opened on */
    for (; owner; owner = owner->next) {
        RmClient *r = owner->node == CONTROL ? owner->roots : NULL;
        while (r && r != root) r = r->next;
        if (r) break;
    }
    NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS ids = {.gpuIds = {s->gpu_id}};
    int rc = owner ? (int)lkl_sys_ioctl((unsigned)fd, RK_NV_ATTACH, (uintptr_t)&ids) : -LKL_EBADF;
    NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TO_FD_PARAMS payload = {.fd = fd};
    payload.object.type = NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM;
    payload.object.data.rmObject.hDevice = device->handle;
    payload.object.data.rmObject.hParent = device->handle;
    payload.object.data.rmObject.hObject = memory->handle;
    NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = root->handle,
        .cmd = NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD, .params = (NvP64)(uintptr_t)&payload, .paramsSize = sizeof(payload)};
    if (!rc) rc = (int)lkl_sys_ioctl((unsigned)owner->fd, RK_NV_CONTROL, (uintptr_t)&info);
    if (!rc && info.status) rc = -LKL_EIO;
    if (!rc) return fd;
    fprintf(stderr, "RK_SCANOUT_EXPORT status=%d rm_status=%u\n", rc, info.status);
    (void)lkl_sys_close((unsigned)fd);
    return rc;
}

static int amd_scanout_image(Session *s, RKScanoutImage *image, RKScanoutFiles *files); /* AMDSession.inc */
static unsigned amd_lent_files(Session *s);

static bool scanout_sane(const RKScanoutImage *image, uint64_t bytes)
{
    return rk_scanout_fits(image, bytes) && image->bytes <= bytes && image->type < 32 && !image->spare &&
        !(image->flags & ~(uint32_t)RK_SCANOUT_MUTABLE);
}

/* The image that the client described, checked, and its files in this task: that of the
 * client's own driver stays the client's, the other is new and the caller's. */
static int scanout_image(Session *s, RKScanoutImage *described, RKScanoutFiles *files)
{
    if (s->amd) return amd_scanout_image(s, described, files);
    RKScanoutImage image;
    memcpy(&image, s->worker->stage, sizeof(image));
    RmClient *root = own_root(s, image.root);
    RmChild *memory = root ? object_for(root, image.memory) : NULL, *device = memory ? object_for(root, memory->parent) : NULL;
    if (!memory || memory->kind != RK_VRAM_OBJECT || !device || device->kind != NV01_DEVICE_0) return -LKL_EACCES;
    File *offer = image.file ? *find(s, image.file) : NULL;
    if (image.file && (!offer || offer->node != CONTROL || !offer->exported || !offer->origin || offer->origin != memory->origin))
        return -LKL_EACCES;
    if (!scanout_sane(&image, memory->bytes)) return -LKL_EINVAL;
    const int fd = export_memory(s, root, device, memory);
    if (fd < 0) return fd;
    *described = image;
    *files = (RKScanoutFiles){s->worker->task, {offer ? offer->fd : -1, fd}};
    return 0;
}

static int scanout_add(Session *s, uint64_t epoch, Reply *out)
{
    if (!s->lease) return -LKL_EACCES;
    if (epoch > UINT32_MAX) return -LKL_EINVAL;
    RKScanoutImage image;
    RKScanoutFiles files;
    int rc = scanout_image(s, &image, &files);
    if (rc) return rc;
    uint32_t buffer = 0;
    rc = rk_scanout_add(s->lease, (uint32_t)epoch, &image, &files, &buffer);
    if (files.file[RK_SCANOUT_MEMORY] >= 0) (void)lkl_sys_close((unsigned)files.file[RK_SCANOUT_MEMORY]);
    out->token = buffer;
    return rc;
}

static int fetch_lent(void *context, int task, int file)
{
    Session *s = context;
    int stuck;
    s->lent_file = rk_fetch_file(task, file, s->worker->user, &stuck);
    if (stuck) { /* this task must not go on with more rights than its client */
        s->sealed = true;
        shutdown(s->worker->socket, SHUT_RDWR);
    }
    return s->lent_file < 0 ? s->lent_file : 0;
}

/* A new file of this client with one image in it, of the game in front or of a page. */
static int scanout_lend(Session *s, const Request *r, Reply *out)
{
    const bool page = r->op == RK_PAGE_LEND;
    const uint64_t name = page ? r->offset : r->resource, form = page ? r->length : r->offset;
    unsigned alive = 0;
    for (File *f = s->files; f; f = f->next)
        for (RmClient *root = f->roots; root; root = root->next)
            for (RmChild *c = root->children; c; c = c->next) alive += c->kind == RK_LENT_OBJECT;
    if (s->amd) alive = amd_lent_files(s); /* an AMD library keeps the files themselves */
    if (alive >= RK_LENT_OBJECTS) return -LKL_ENOSPC; /* give the former game's images back first */
    if (s->sealed || name > UINT32_MAX || form >= RK_SCANOUT_FORMS) return -LKL_EINVAL;
    File *f = calloc(1, sizeof(*f));
    if (!f) return -LKL_ENOMEM;
    RKScanoutImage image;
    const int rc = page ? rk_page_lend(rk_scanout_pages(s->worker->scanout), s, s->worker->scanout_rank, r->resource, (uint32_t)name,
                                       (unsigned)form, fetch_lent, s, &image) :
        rk_scanout_lend(s->lease, (uint32_t)name, (unsigned)form, fetch_lent, s, &image);
    /* Also in a quiet run: there are few, and only they tell how far a card gets. */
    (void)(fprintf)(stderr, "RK_SCANOUT_LEND page=%d image=%llu form=%llu alive=%u status=%d\n", page, name, form, alive, rc);
    if (rc) { free(f); return rc; }
    ++s->worker->opened;
    f->fd = s->lent_file;
    f->node = RK_LENT_FILE;
    f->bytes = image.bytes;
    do { f->id = token(); } while (*find(s, f->id));
    f->next = s->files;
    s->files = f;
    out->token = f->id;
    memcpy(s->worker->stage, &image, sizeof(image));
    return 0;
}

/* What the file says about itself: the device and the exporting driver's note. */
static int lent_info(Session *s, const Request *r, Reply *out)
{
    File *ctl = *find(s, r->resource), *file = *find(s, r->length);
    RmClient *root = ctl && ctl->node == CONTROL && r->offset <= UINT32_MAX ? *session_slot(ctl, (uint32_t)r->offset) : NULL;
    if (!root || !file || file->node != RK_LENT_FILE) return -LKL_EACCES;
    NV0000_CTRL_OS_UNIX_GET_EXPORT_OBJECT_INFO_PARAMS what = {.fd = file->fd};
    NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = root->handle,
        .cmd = NV0000_CTRL_CMD_OS_UNIX_GET_EXPORT_OBJECT_INFO, .params = (NvP64)(uintptr_t)&what, .paramsSize = sizeof(what)};
    ++s->worker->queries;
    const int rc = (int)lkl_sys_ioctl((unsigned)ctl->fd, RK_NV_CONTROL, (uintptr_t)&info);
    out->token = info.status;
    (void)(fprintf)(stderr, "RK_LENT_INFO objects=%u device=%u note=%d status=%d rm_status=%u\n", what.maxObjects, what.deviceInstance,
                    memcmp(what.metadata, (const uint8_t[sizeof(what.metadata)]){0}, sizeof(what.metadata)) != 0, rc, info.status);
    what.fd = -1;
    if (!rc && !info.status) memcpy(s->worker->stage, &what, sizeof(what));
    return rc;
}

static int lent_import(Session *s, const Request *r, Reply *out)
{
    RKImport op;
    memcpy(&op, s->worker->stage, sizeof(op));
    File *ctl = *find(s, r->resource), *file = *find(s, op.file);
    RmClient *root = ctl && ctl->node == CONTROL ? *session_slot(ctl, (uint32_t)(r->offset >> 32)) : NULL;
    RmChild *device = root ? object_for(root, (uint32_t)r->offset) : NULL;
    if (!device || device->kind != NV01_DEVICE_0 || !file || file->node != RK_LENT_FILE || op.list > 1 || r->length ||
        op.alias == UINT32_MAX || op.alias == root->alias || object_for(root, op.alias)) return -LKL_EACCES;
    NV0000_CTRL_OS_UNIX_IMPORT_OBJECTS_FROM_FD_PARAMS list = {.fd = file->fd, .hParent = device->handle, .numObjects = 1};
    NV0000_CTRL_OS_UNIX_IMPORT_OBJECT_FROM_FD_PARAMS one = {.fd = file->fd};
    one.object.type = NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM;
    one.object.data.rmObject.hDevice = one.object.data.rmObject.hParent = device->handle;
    NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = root->handle,
        .cmd = op.list ? NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECTS_FROM_FD : NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD,
        .params = op.list ? (NvP64)(uintptr_t)&list : (NvP64)(uintptr_t)&one, .paramsSize = op.list ? sizeof(list) : sizeof(one)};
    ++s->worker->queries;
    int rc = (int)lkl_sys_ioctl((unsigned)ctl->fd, RK_NV_CONTROL, (uintptr_t)&info);
    const NvHandle handle = op.list ? list.objects[0] : one.object.data.rmObject.hObject;
    out->token = (uint64_t)info.status << 32;
    (void)(fprintf)(stderr, "RK_LENT_IMPORT list=%u bytes=%llu type=%u status=%d rm_status=%u\n", op.list, file->bytes,
            op.list ? list.objectTypes[0] : NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_TYPE_VIDMEM, rc, info.status);
    if (rc || info.status) return rc;
    RmChild *memory = !handle || (op.list && list.objectTypes[0] != NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_TYPE_VIDMEM) ? NULL :
        adopt_object(s, root, op.alias, device->alias, RK_LENT_OBJECT, device->domain, handle);
    if (!memory) {
        NVOS00_PARAMETERS undo = {.hRoot = root->handle, .hObjectParent = device->handle, .hObjectOld = handle};
        if (handle) (void)lkl_sys_ioctl((unsigned)ctl->fd, RK_NV_CLOSE, (uintptr_t)&undo);
        return -LKL_EIO;
    }
    memory->bytes = file->bytes;
    out->token |= memory->alias;
    return 0;
}

static int scanout_configure(Session *s)
{
    struct { char connector[32]; uint32_t mode[3], reserved; } wish;
    memcpy(&wish, s->worker->stage, sizeof(wish));
    if (wish.reserved || !memchr(wish.connector, 0, sizeof(wish.connector))) return -LKL_EINVAL;
    for (const char *c = wish.connector; *c; ++c) if (*c <= ' ' || *c > '~') return -LKL_EINVAL;
    return rk_scanout_configure(s->lease, wish.connector[0] ? wish.connector : NULL, wish.mode);
}

static void scanout_end(Session *s)
{
    rk_scanout_leave(s->lease);
    s->lease = NULL;
    /* A client that keeps its view keeps only this abandoned page. */
    if (s->scanout_page) (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)s->scanout_page, RK_SCANOUT_PAGE);
    s->scanout_page = NULL;
}

/* The stream keeps its files open in this task: a second one of the client's own offer,
 * which the client may close, and the new one. */
static int page_add(Session *s, uint64_t stream, Reply *out)
{
    RKScanoutImage image;
    RKScanoutFiles files;
    int rc = scanout_image(s, &image, &files);
    if (rc) return rc;
    int *const offer = &files.file[RK_SCANOUT_OFFER], *const made = &files.file[RK_SCANOUT_MEMORY];
    if (*offer >= 0) rc = *offer = (int)lkl_sys_fcntl((unsigned)*offer, LKL_F_DUPFD_CLOEXEC, 0);
    uint32_t buffer = 0;
    if (rc >= 0) rc = (image.fourcc != RK_PAGE_FORMAT && (image.fourcc != RK_PAGE_HDR || image.flags)) ?
        -LKL_EINVAL : rk_page_add(rk_scanout_pages(s->worker->scanout), s, stream, &image, &files, &buffer);
    if (rc < 0) {
        if (*offer >= 0) (void)lkl_sys_close((unsigned)*offer);
        if (*made >= 0) (void)lkl_sys_close((unsigned)*made);
    }
    out->token = buffer;
    return rc;
}

static int page_request(Session *s, const Request *r, Reply *out)
{
    if (!s->worker->scanout) return -LKL_EACCES;
    RKPages *const pages = rk_scanout_pages(s->worker->scanout);
    const unsigned rank = s->worker->scanout_rank;
    if (r->op == RK_PAGE_OPEN) {
        if (r->offset || r->length || (r->resource && r->resource != RK_PAGE_HDR && r->resource != RK_PAGE_SDR10))
            return -LKL_EINVAL;
        if (!r->resource) return rk_page_open(pages, s, &out->token);
        if (r->resource == RK_PAGE_SDR10) {
            if (!rk_scanout_sdr10_ready(s->worker->scanout)) return -LKL_EOPNOTSUPP;
            return rk_page_open_sdr10(pages, s, &out->token);
        }
        if (!rk_scanout_hdr_ready(s->worker->scanout)) return -LKL_EOPNOTSUPP;
        return rk_page_open_hdr(pages, s, &out->token);
    }
    if (r->op == RK_PAGE_LEND) return scanout_lend(s, r, out);
    if (r->length || r->offset > (r->op == RK_PAGE_SHOW ? UINT32_MAX : 0)) return -LKL_EINVAL;
    if (r->op == RK_PAGE_ADD) return page_add(s, r->resource, out);
    if (r->op == RK_PAGE_CLOSE) return rk_page_close(pages, s, r->resource);
    if (r->op == RK_PAGE_LEAVE) return rk_page_leave(pages, s, rank, r->resource);
    if (r->op == RK_PAGE_SHOW) {
        uint32_t busy = 0;
        const int rc = rk_page_show(pages, s, r->resource, (uint32_t)r->offset, &busy);
        out->token = busy;
        return rc;
    }
    ReadyPagePicture picture = {0};
    const int rc = rk_page_take(pages, s, rank, r->resource, &picture);
    memcpy(s->worker->stage, &picture, sizeof(picture));
    return rc;
}

static int scanout_request(Session *s, const Request *r, Reply *out)
{
    if (r->op >= RK_PAGE_OPEN) return page_request(s, r, out);
    /* OPEN with an explicit FourCC negotiates an existing library lease.
     * Legacy OPEN keeps the original zero arguments and memory grant. */
    if (r->op == RK_SCANOUT_OPEN && r->resource == RK_SCANOUT_COLOR) {
        if (!s->lease || r->length || r->offset > UINT32_MAX) return -LKL_EINVAL;
        struct RKColorReply selected = {0};
        memcpy(&selected.color, s->worker->stage, sizeof(selected.color));
        const int rc = rk_scanout_color(s->lease, (uint32_t)r->offset, &selected);
        if (!rc) memcpy(s->worker->stage, &selected, sizeof(selected));
        return rc;
    }
    if (r->op == RK_SCANOUT_OPEN && r->resource) {
        if (!s->lease || r->length || r->offset > UINT32_MAX ||
            (r->resource != RK_SCANOUT_SDR && r->resource != RK_SCANOUT_HDR)) return -LKL_EINVAL;
        ReadyScanoutMode mode;
        const int rc = rk_scanout_hdr(s->lease, (uint32_t)r->offset, r->resource == RK_SCANOUT_HDR, &mode);
        if (!rc) memcpy(s->worker->stage, &mode, sizeof(mode));
        return rc;
    }
    if (r->op == RK_SCANOUT_SHOW)
        return s->lease && r->resource <= UINT32_MAX && r->offset <= UINT32_MAX ?
            rk_scanout_show(s->lease, (uint32_t)r->resource, (uint32_t)r->offset, r->length) : -LKL_EACCES;
    if (r->op == RK_SCANOUT_ADD) return r->offset || r->length ? -LKL_EINVAL : scanout_add(s, r->resource, out);
    if (r->op == RK_LENT_INFO) return lent_info(s, r, out);
    if (r->op == RK_LENT_IMPORT) return lent_import(s, r, out);
    if (r->op >= RK_SCANOUT_COMPOSE && !s->lease) return -LKL_EACCES; /* the broker checks its rank */
    if (r->op == RK_SCANOUT_LEND) return r->length ? -LKL_EINVAL : scanout_lend(s, r, out);
    if (r->op == RK_SCANOUT_COMPOSE)
        return r->resource || r->offset > 1 || r->length ? -LKL_EINVAL : rk_scanout_compose(s->lease, r->offset);
    if (r->resource || r->offset || r->length) return -LKL_EINVAL;
    if (r->op == RK_SCANOUT_OPEN) return scanout_open(s);
    if (r->op == RK_SCANOUT_CONFIGURE) return scanout_configure(s);
    if (r->op == RK_SCANOUT_RELEASE) return rk_scanout_release(s->lease);
    if (r->op == RK_SCANOUT_WATCH) {
        ReadyScanoutShown shown;
        const int rc = rk_scanout_watch(s->lease, &shown);
        memcpy(s->worker->stage, &shown, sizeof(shown));
        return rc;
    }
    if (r->op == RK_SCANOUT_TAKE) {
        ReadyScanoutPicture picture;
        const int rc = rk_scanout_take(s->lease, &picture);
        memcpy(s->worker->stage, &picture, sizeof(picture));
        return rc;
    }
    scanout_end(s);
    return 0;
}
