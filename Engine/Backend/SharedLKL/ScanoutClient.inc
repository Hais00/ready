/* SPDX-License-Identifier: GPL-3.0-only
 * The monitor, from a client. Vulkan has no name for the RM object behind a
 * VkDeviceMemory, so the client notes the one that its own ICD allocates while
 * the port calls vkAllocateMemory on the same thread. */
#include "ScanoutClient.h"
#include "Pages.h"

/* A browser page and a monitor image may be created in different threads.
 * Do not let one allocation take the other one's name or placement policy. */
static _Thread_local struct {
    bool active, contiguous;
    uint32_t root, memory;
    uint64_t bytes, scanout_bytes;
} watched;

static void name_memory(uint32_t root, const RKReserve *got, uint32_t memory)
{
    if (!rk_scanout_backing(got, 1) || got->size <= watched.bytes) return;
    watched.root = root;
    watched.memory = memory;
    watched.bytes = got->size;
    watched.contiguous = rk_scanout_contiguous(got);
}

void rk_memory_watch(uint64_t scanout_bytes)
{
    watched = (__typeof__(watched)){.active = true, .scanout_bytes = scanout_bytes};
}

bool rk_memory_named(uint64_t bytes, uint32_t *root, uint32_t *memory)
{
    const bool found = watched.bytes >= bytes && watched.memory;
    *root = watched.root;
    *memory = watched.memory;
    watched.active = false;
    if (watched.scanout_bytes && found && !watched.contiguous) {
        (void)(fprintf)(stderr, "READY_SCANOUT_PORT refused non-contiguous display allocation bytes=%llu\n", watched.bytes);
        return false;
    }
    return found;
}

static struct {
    pthread_t thread;
    const char *step;
} noted; /* under the lock */

void rk_share_note(const char *step)
{
    pthread_mutex_lock(&lock);
    noted = (__typeof__(noted)){pthread_self(), step};
    pthread_mutex_unlock(&lock);
}

/* Handles, addresses and contents are left out. */
static void note_request(int fd, unsigned long request, const void *argument, long status)
{
    if (!noted.step || !pthread_equal(noted.thread, pthread_self())) return;
    const LocalObject *file = *lookup(-1, fd);
    unsigned what = 0, bytes = 0, flags = 0, rm = 0;
    if (request == RK_NV_CONTROL) {
        const NVOS54_PARAMETERS *p = argument;
        what = p->cmd; bytes = p->paramsSize; flags = p->flags; rm = p->status;
    } else if (request == RK_NV_OPEN64 || request == RK_NV_OPEN21) {
        const NVOS64_PARAMETERS *p = argument; /* the two records begin alike */
        what = p->hClass;
        rm = request == RK_NV_OPEN64 ? p->status : ((const NVOS21_PARAMETERS *)argument)->status;
    } else if (request == RK_NV_HEAP) {
        const NVOS32_PARAMETERS *p = argument;
        what = p->function; rm = p->status;
        if (what == NVOS32_FUNCTION_ALLOC_SIZE) { bytes = (unsigned)p->data.AllocSize.size; flags = p->data.AllocSize.flags; }
    } else if (request == RK_NV_BIND_DMA) {
        const NVOS46_PARAMETERS *p = argument;
        bytes = (unsigned)p->length; flags = p->flags; rm = p->status;
    } else if (request == RK_NV_DUP) rm = ((const NVOS55_PARAMETERS *)argument)->status;
    (void)(fprintf)(stderr, "READY_SHARE step=%s type=%#lx nr=%#lx size=%lu command=%#x params=%u flags=%#x known_file=%d status=%ld "
                    "rm_status=%#x\n", noted.step, request >> 8 & 255, request & 255, request >> 16 & 16383, what, bytes, flags,
                    file != NULL, status, rm);
}

static void note_call(long nr, const long *a, long status)
{
    if (!noted.step || !pthread_equal(noted.thread, pthread_self())) return;
    (void)(fprintf)(stderr, "READY_SHARE step=%s call=%ld argument=%ld status=%ld\n", noted.step, nr,
                    nr == __lkl__NR_fcntl ? a[1] : 0, status);
}

uint64_t rk_file_name(int fd)
{
    pthread_mutex_lock(&lock);
    const LocalObject *file = service ? *lookup(-1, fd) : NULL;
    const uint64_t id = file && !file->pipe ? file->id : 0;
    pthread_mutex_unlock(&lock);
    return id;
}

void rk_file_close(int fd)
{
    pthread_mutex_lock(&lock);
    if (service && *lookup(-1, fd)) (void)close_local(lookup(-1, fd));
    pthread_mutex_unlock(&lock);
}

/* Memory that leaves this process, or comes into it, through a file. Out: the
 * client's own object into its own file. In: only from a file that the owner lent. */
static bool shares_memory(unsigned command)
{
    return command == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD || command == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECTS_TO_FD ||
           command == NV0000_CTRL_CMD_OS_UNIX_GET_EXPORT_OBJECT_INFO ||
           command == NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD || command == NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECTS_FROM_FD;
}

static int share_memory(LocalObject *obj, NVOS54_PARAMETERS *info)
{
    union {
        NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TO_FD_PARAMS out;
        NV0000_CTRL_OS_UNIX_EXPORT_OBJECTS_TO_FD_PARAMS out_list;
        NV0000_CTRL_OS_UNIX_GET_EXPORT_OBJECT_INFO_PARAMS info;
        NV0000_CTRL_OS_UNIX_IMPORT_OBJECT_FROM_FD_PARAMS in;
        NV0000_CTRL_OS_UNIX_IMPORT_OBJECTS_FROM_FD_PARAMS in_list;
    } p;
    void *const target = (void *)(uintptr_t)info->params;
    const unsigned cmd = info->cmd;
    const bool list = cmd == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECTS_TO_FD || cmd == NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECTS_FROM_FD;
    const size_t size = cmd == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD ? sizeof(p.out) :
        cmd == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECTS_TO_FD ? sizeof(p.out_list) :
        cmd == NV0000_CTRL_CMD_OS_UNIX_GET_EXPORT_OBJECT_INFO ? sizeof(p.info) :
        cmd == NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD ? sizeof(p.in) : sizeof(p.in_list);
    if (info->flags || !info->hClient || info->hClient != info->hObject || info->paramsSize != size || load_data(&p, target, size))
        return -LKL_EINVAL;
    const uint64_t root = (uint64_t)info->hClient << 32;
    uint64_t out = 0;
    int rc;
    if (cmd == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD || cmd == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECTS_TO_FD) {
        LocalObject *file = *lookup(-1, list ? p.out_list.fd : p.out.fd);
        printf("RK_NV_EXPORT list=%d local=%d\n", list, file != NULL);
        if (!file || (list ? p.out_list.numObjects != 1 || p.out_list.index || p.out_list.maxObjects != 1 :
                      p.out.flags || p.out.object.type != NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM)) return -LKL_EOPNOTSUPP;
        RKExport op = list ? (RKExport){.file = file->id, .device = p.out_list.hDevice, .parent = p.out_list.hDevice,
                                        .object = p.out_list.objects[0], .list = 1} :
            (RKExport){.file = file->id, .device = p.out.object.data.rmObject.hDevice, .parent = p.out.object.data.rmObject.hParent,
                       .object = p.out.object.data.rmObject.hObject};
        if (list) memcpy(op.note, p.out_list.metadata, sizeof(op.note));
        memcpy(service->stage, &op, sizeof(op));
        rc = rk_call(service, RK_NV_EXPORT_PAGE, obj->id, root | op.device, 0, &out);
        info->status = (NvU32)out;
        return rc;
    }
    LocalObject *file = *lookup(-1, cmd == NV0000_CTRL_CMD_OS_UNIX_GET_EXPORT_OBJECT_INFO ? p.info.fd : list ? p.in_list.fd : p.in.fd);
    if (!file) return -LKL_EBADF;
    if (cmd == NV0000_CTRL_CMD_OS_UNIX_GET_EXPORT_OBJECT_INFO) {
        const int fd = p.info.fd;
        rc = rk_call(service, RK_LENT_INFO, obj->id, info->hClient, file->id, &out);
        info->status = (NvU32)out;
        if (rc || out) return rc;
        memcpy(&p.info, service->stage, sizeof(p.info));
        p.info.fd = fd;
        return store_data(target, &p.info, sizeof(p.info));
    }
    if (list ? p.in_list.numObjects != 1 || p.in_list.index : p.in.object.type != NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM)
        return -LKL_EOPNOTSUPP;
    const RKImport op = {file->id, list ? p.in_list.objects[0] : p.in.object.data.rmObject.hObject, list};
    memcpy(service->stage, &op, sizeof(op));
    rc = rk_call(service, RK_LENT_IMPORT, obj->id, root | (list ? p.in_list.hParent : p.in.object.data.rmObject.hParent), 0, &out);
    info->status = (NvU32)(out >> 32);
    if (rc || info->status) return rc;
    if (list) {
        p.in_list.objects[0] = (NvHandle)out;
        p.in_list.objectTypes[0] = NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_TYPE_VIDMEM;
    } else p.in.object.data.rmObject.hObject = (NvHandle)out;
    return store_data(target, &p, size);
}

int rk_monitor_open(ReadyScanoutMode *mode, RKScanoutPage **page)
{
    mach_port_t reply = MACH_PORT_NULL;
    uint64_t nonce = 0;
    pthread_mutex_lock(&lock);
    int rc = service ? 0 : -LKL_ENOTCONN;
    if (!rc && !*page) {
        do { arc4random_buf(&nonce, sizeof(nonce)); } while (!nonce);
        if (rk_view_request(service->grants, nonce, &reply)) rc = -LKL_EIO;
    }
    if (!rc) {
        memcpy(service->stage, &nonce, sizeof(nonce));
        rc = rk_call(service, RK_SCANOUT_OPEN, 0, 0, 0, NULL);
        if (!rc || rc == -LKL_ENODEV) memcpy(mode, service->stage, sizeof(*mode));
    }
    void *view = NULL;
    if (nonce && (!rc || rc == -LKL_ENODEV)) {
        if (rk_view_receive(&reply, nonce, RK_SCANOUT_PAGE, false, &view)) rc = -LKL_EIO;
        else *page = view;
    }
    if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    pthread_mutex_unlock(&lock);
    return rc;
}

int rk_monitor_color(ReadyScanoutMode *mode, ReadyDisplayColor *color)
{
    pthread_mutex_lock(&lock);
    if (service) memcpy(service->stage, color, sizeof(*color));
    const int rc = service ? rk_call(service, RK_SCANOUT_OPEN, RK_SCANOUT_COLOR, mode->epoch, 0, NULL) : -LKL_ENOTCONN;
    if (!rc) {
        struct RKColorReply reply;
        memcpy(&reply, service->stage, sizeof(reply));
        *mode = reply.mode;
        *color = reply.color;
    }
    pthread_mutex_unlock(&lock);
    return rc;
}

int rk_monitor_hdr(ReadyScanoutMode *mode, bool enable)
{
    pthread_mutex_lock(&lock);
    const unsigned format = enable ? RK_SCANOUT_HDR : RK_SCANOUT_SDR;
    const int rc = service ? rk_call(service, RK_SCANOUT_OPEN, format, mode->epoch, 0, NULL) : -LKL_ENOTCONN;
    if (!rc) memcpy(mode, service->stage, sizeof(*mode));
    pthread_mutex_unlock(&lock);
    return rc;
}

int rk_monitor_add(uint32_t epoch, const RKScanoutImage *image, uint32_t *buffer)
{
    uint64_t out = 0;
    pthread_mutex_lock(&lock);
    if (service) memcpy(service->stage, image, sizeof(*image));
    const int rc = service ? rk_call(service, RK_SCANOUT_ADD, epoch, 0, 0, &out) : -LKL_ENOTCONN;
    pthread_mutex_unlock(&lock);
    *buffer = (uint32_t)out;
    return rc;
}

int rk_monitor_show(uint32_t epoch, uint32_t buffer, uint64_t serial)
{
    pthread_mutex_lock(&lock);
    const int rc = service ? rk_call(service, RK_SCANOUT_SHOW, epoch, buffer, serial, NULL) : -LKL_ENOTCONN;
    pthread_mutex_unlock(&lock);
    return rc;
}

int rk_monitor_compose(bool on)
{
    pthread_mutex_lock(&lock);
    const int rc = service ? rk_call(service, RK_SCANOUT_COMPOSE, 0, on, 0, NULL) : -LKL_ENOTCONN;
    pthread_mutex_unlock(&lock);
    return rc;
}

int rk_monitor_take(ReadyScanoutPicture *picture)
{
    pthread_mutex_lock(&lock);
    const int rc = service ? rk_call(service, RK_SCANOUT_TAKE, 0, 0, 0, NULL) : -LKL_ENOTCONN;
    if (!rc) memcpy(picture, service->stage, sizeof(*picture));
    pthread_mutex_unlock(&lock);
    return rc;
}

int rk_monitor_watch(ReadyScanoutShown *shown)
{
    pthread_mutex_lock(&lock);
    const int rc = service ? rk_call(service, RK_SCANOUT_WATCH, 0, 0, 0, NULL) : -LKL_ENOTCONN;
    if (!rc) memcpy(shown, service->stage, sizeof(*shown));
    pthread_mutex_unlock(&lock);
    return rc;
}

int rk_monitor_release(void)
{
    pthread_mutex_lock(&lock);
    const int rc = service ? rk_call(service, RK_SCANOUT_RELEASE, 0, 0, 0, NULL) : -LKL_ENOTCONN;
    pthread_mutex_unlock(&lock);
    return rc;
}

static int borrow(unsigned op, uint64_t a, uint64_t b, uint64_t c, RKScanoutImage *description, int *fd)
{
    uint64_t id = 0;
    pthread_mutex_lock(&lock);
    int rc = service ? rk_call(service, op, a, b, c, &id) : -LKL_ENOTCONN;
    if (!rc) {
        memcpy(description, service->stage, sizeof(*description));
        *fd = rc = publish(-1, id, false);
        if (rc < 0) (void)rk_call(service, RK_FS_CLOSE, id, 0, 0, NULL);
        else {
            if (rk_amd_client) (*lookup(-1, rc))->amd = AMD_OTHER; /* a dma-buf RADV imports */
            rc = 0;
        }
    }
    pthread_mutex_unlock(&lock);
    return rc;
}

int rk_monitor_lend(uint32_t image, unsigned form, RKScanoutImage *description, int *fd)
{
    return borrow(RK_SCANOUT_LEND, image, form, 0, description, fd);
}

static int page_call(unsigned op, uint64_t stream, uint64_t offset, const void *in, void *out, size_t size, uint64_t *answer)
{
    pthread_mutex_lock(&lock);
    if (service && in) memcpy(service->stage, in, size);
    const int rc = service ? rk_call(service, op, stream, offset, 0, answer) : -LKL_ENOTCONN;
    if (!rc && out) memcpy(out, service->stage, size);
    pthread_mutex_unlock(&lock);
    return rc;
}
int rk_stream_open(uint64_t *stream) { return page_call(RK_PAGE_OPEN, 0, 0, NULL, NULL, 0, stream); }
int rk_stream_open_hdr(uint64_t *stream) { return page_call(RK_PAGE_OPEN, RK_PAGE_HDR, 0, NULL, NULL, 0, stream); }
int rk_stream_open_sdr10(uint64_t *stream) { return page_call(RK_PAGE_OPEN, RK_PAGE_SDR10, 0, NULL, NULL, 0, stream); }
int rk_stream_close(uint64_t stream) { return page_call(RK_PAGE_CLOSE, stream, 0, NULL, NULL, 0, NULL); }
int rk_stream_leave(uint64_t stream) { return page_call(RK_PAGE_LEAVE, stream, 0, NULL, NULL, 0, NULL); }
int rk_stream_take(uint64_t stream, ReadyPagePicture *picture) { return page_call(RK_PAGE_TAKE, stream, 0, NULL, picture, sizeof(*picture), NULL); }
int rk_stream_add(uint64_t stream, const RKScanoutImage *image, uint32_t *buffer)
{
    uint64_t answer = 0;
    const int rc = page_call(RK_PAGE_ADD, stream, 0, image, NULL, sizeof(*image), &answer);
    *buffer = (uint32_t)answer;
    return rc;
}
int rk_stream_show(uint64_t stream, uint32_t buffer, uint32_t *busy)
{
    uint64_t answer = 0;
    const int rc = page_call(RK_PAGE_SHOW, stream, buffer, NULL, NULL, 0, &answer);
    if (!rc) *busy = (uint32_t)answer;
    return rc;
}
int rk_stream_lend(uint64_t stream, uint32_t buffer, unsigned form, RKScanoutImage *description, int *fd)
{
    return borrow(RK_PAGE_LEND, stream, buffer, form, description, fd);
}

int rk_monitor_configure(const char *connector, const uint32_t mode[3])
{
    struct { char connector[32]; uint32_t mode[3], reserved; } wish = {.mode = {mode[0], mode[1], mode[2]}};
    if (connector && strlcpy(wish.connector, connector, sizeof(wish.connector)) >= sizeof(wish.connector)) return -LKL_EINVAL;
    pthread_mutex_lock(&lock);
    if (service) memcpy(service->stage, &wish, sizeof(wish));
    const int rc = service ? rk_call(service, RK_SCANOUT_CONFIGURE, 0, 0, 0, NULL) : -LKL_ENOTCONN;
    pthread_mutex_unlock(&lock);
    return rc;
}

void rk_monitor_end(RKScanoutPage *page)
{
    pthread_mutex_lock(&lock);
    if (service) (void)rk_call(service, RK_SCANOUT_END, 0, 0, 0, NULL);
    pthread_mutex_unlock(&lock);
    if (page) (void)rk_view_drop(page, RK_SCANOUT_PAGE);
}
