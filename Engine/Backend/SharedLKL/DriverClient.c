/* SPDX-License-Identifier: GPL-3.0-only
 * Translate a closed set of public Linux DRM calls locally. In particular
 * neither the pointer-bearing drm_version nor a kernel fd crosses IPC. */
#include "DriverClient.h"
#include "Version.h"
#include <lkl.h>
#include <lkl/linux/fcntl.h>
#include <lkl/linux/stat.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include "ready_linux_drm.h"
#ifdef READY_LKL_CONTROL_LAB
#include "Control.h"
#include "NVGraph.h"
#include "NVExports.h"
#include "NVUvm.h"
#include <lkl/linux/sysinfo.h>
#include <mach/mach_host.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#endif

typedef struct LocalObject {
    uint64_t id;
    int number, on; /* on >= 0 denotes a GEM handle scoped to a render fd */
    bool seed;
    struct LocalObject *next;
#ifdef READY_LKL_CONTROL_LAB
    void *view; /* lent range waiting for this file's mmap */
    uint64_t view_bytes;
    bool view_writable;
    uint32_t slot, seen; /* counter in the event page */
    struct Pipe *pipe;
    bool writer, nonblock;
    uint64_t control; /* of a card's file: the control file it was registered with */
    unsigned amd;     /* AMDClient.inc: what this number is for an AMD card */
#endif
} LocalObject;

/* Error-checking: a managed-memory fault taken by the thread that holds it says so
 * instead of waiting for itself (ManagedClient.inc). */
static pthread_mutex_t lock = PTHREAD_ERRORCHECK_MUTEX_INITIALIZER;
static LocalObject *objects;
static RKClient *service;
#ifdef READY_LKL_CONTROL_LAB
static void amd_summary(void); /* AMDClient.inc */
void rk_elf_managed_summary(void); /* ManagedClient.inc */
#endif
static unsigned opened, versions, caps, imports, exports, refused;

#ifdef READY_LKL_CONTROL_LAB
/* Notes of the discovery lab, one test per line. */
bool rk_quiet;
#define printf(...) ((void)(rk_quiet || printf(__VA_ARGS__)))

/* The driver of this same process passes these addresses. A wrong one stops this
 * process, as it would in any library, and never the owner. */
static int load_data(void *out, const void *input, size_t bytes)
{
    if (!input) return -LKL_EFAULT;
    memcpy(out, input, bytes);
    return 0;
}

static int store_data(void *dest, const void *in, size_t bytes)
{
    if (!bytes) return 0;
    if (!dest) return -LKL_EFAULT;
    memcpy(dest, in, bytes);
    return 0;
}
#else
static int load_data(void *out, const void *input, size_t bytes)
{
    mach_vm_size_t n = 0;
    if (!input || (uintptr_t)input > UINTPTR_MAX - bytes || mach_vm_read_overwrite(mach_task_self(),
        (uintptr_t)input, bytes, (uintptr_t)out, &n) || n != bytes) return -LKL_EFAULT;
    return 0;
}

static int store_data(void *dest, const void *in, size_t bytes)
{
    if (!bytes) return 0;
    if (!dest || (uintptr_t)dest > UINTPTR_MAX - bytes || bytes > UINT32_MAX ||
        mach_vm_write(mach_task_self(), (uintptr_t)dest, (uintptr_t)in, (unsigned)bytes))
        return -LKL_EFAULT;
    return 0;
}
#endif

static LocalObject **lookup(int on, int num)
{
    LocalObject **link = &objects;
    while (*link && ((*link)->on != on || (*link)->number != num)) link = &(*link)->next;
    return link;
}

static int publish(int on, uint64_t id, bool seed)
{
    int number = on < 0 ? 3 : 1;
    for (LocalObject *obj = objects; obj; obj = obj->next)
        if (obj->on == on && obj->id == id) return obj->number;
    while (number < (1 << 24) && *lookup(on, number)) ++number;
    /* Ready already reserves the upper range for Darwin host files. */
    if (number >= (1 << 24)) return -LKL_EMFILE;
    LocalObject *item = calloc(1, sizeof(*item));
    if (!item) return -LKL_ENOMEM;
    *item = (LocalObject){.id = id, .number = number, .on = on, .seed = seed, .next = objects};
    objects = item;
    return number;
}

#ifdef READY_LKL_CONTROL_LAB
static void drop_pipe(LocalObject *end);
static void transit_reap(void);
#endif
static int close_local(LocalObject **link)
{
    LocalObject *obj = *link;
    if (!obj || obj->on >= 0) return -LKL_EBADF;
    int status = 0;
#ifdef READY_LKL_CONTROL_LAB
    bool shared = obj->pipe != NULL; /* a pipe exists only here */
    for (LocalObject *same = objects; same; same = same->next)
        shared |= same != obj && same->on < 0 && same->id == obj->id; /* dup() */
    if (!shared)
#endif
    status = rk_call(service, service->join.flags == RK_DISCOVER ? RK_FS_CLOSE :
                     obj->seed ? RK_DROP : RK_FILE_CLOSE, obj->id, 0, 0, NULL);
#ifdef READY_LKL_CONTROL_LAB
    if (obj->pipe) drop_pipe(obj);
    if (obj->view) (void)rk_view_drop(obj->view, obj->view_bytes);
#endif
    *link = obj->next;
    for (LocalObject **cur = &objects; *cur; ) {
        LocalObject *g = *cur;
        if (g->on == obj->number) { *cur = g->next; free(g); }
        else cur = &g->next;
    }
    free(obj);
#ifdef READY_LKL_CONTROL_LAB
    transit_reap(); /* descriptors that were on their way to a socket closed just now (WaitClient.inc) */
#endif
    return status;
}

static int install_fd(unsigned op, uint64_t id, uint64_t second, unsigned flags)
{
    uint64_t resource = 0;
    int rc = rk_call(service, op, id, second, flags, &resource);
    if (rc) return rc;
    rc = publish(-1, resource, op == RK_CREATE);
    if (rc < 0) (void)rk_call(service, op == RK_CREATE ? RK_DROP : RK_FILE_CLOSE, resource, 0, 0, NULL);
    return rc;
}

uint64_t rk_elf_requests(void)
{
    return service ? service->sequence : 0;
}

/* Test only: wait for a stage of the group, or announce one. */
int rk_elf_stage(unsigned wait, unsigned announce)
{
    pthread_mutex_lock(&lock);
    int rc = service ? rk_call(service, announce ? RK_TEST_READY : RK_TEST_EXITED, 0, announce ? announce : wait, 0, NULL) : -1;
    pthread_mutex_unlock(&lock);
    return rc;
}

void rk_elf_start(RKClient *client)
{
    service = client;
}

int rk_elf_seed(void)
{
    pthread_mutex_lock(&lock);
    int fd = install_fd(RK_CREATE, 0, 0, 0);
    pthread_mutex_unlock(&lock);
    return fd;
}

int rk_elf_end(void)
{
    pthread_mutex_lock(&lock);
    int status = 0;
    unsigned pending = 0;
    while (objects) {
        LocalObject **p = &objects;
        while (*p && (*p)->on >= 0) p = &(*p)->next;
        if (!*p) { status = -LKL_EIO; break; }
        ++pending;
        if (close_local(p)) status = -LKL_EIO;
    }
#ifdef READY_LKL_CONTROL_LAB
    amd_summary();
    rk_elf_managed_summary();
#endif
    service = NULL;
    printf("RK_ELF opens=%u versions=%u caps=%u imports=%u exports=%u refused=%u reclaimed=%u status=%d\n",
           opened, versions, caps, imports, exports, refused, pending, status);
    pthread_mutex_unlock(&lock);
    return status;
}

static bool exact_render(const char *input)
{
    static const char name[] = "/dev/dri/renderD128";
    char local[sizeof(name)];
    return !load_data(local, input, sizeof(local)) && !memcmp(name, local, sizeof(local));
}

#ifdef READY_LKL_CONTROL_LAB
#include "WaitClient.inc"
#include "FilesClient.inc"
#include "ControlClient.inc"
#include "AMDClient.inc"
#endif

bool rk_elf_try(long nr, const long *args, long *result)
{
    if (!service || !args || !result || getpid() != service->pid) return false;
    bool handled = true;
#ifdef READY_LKL_CONTROL_LAB
    if (service->join.flags == RK_DISCOVER && waiting_call(nr, args, result)) return true;
#endif
    pthread_mutex_lock(&lock);
#ifdef READY_LKL_CONTROL_LAB
    if (service->join.flags == RK_DISCOVER) {
        handled = control_call(nr, args, result);
        note_call(nr, args, handled ? *result : -LKL_ENOSYS);
        pthread_mutex_unlock(&lock);
        return handled;
    }
#endif
    int rc = -LKL_EBADF;
    if (nr == __lkl__NR_openat && exact_render((const char *)args[1])) {
        if ((int)args[0] != LKL_AT_FDCWD || (args[2] & ~(LKL_O_CLOEXEC | LKL_O_LARGEFILE)) != LKL_O_RDWR)
            rc = -LKL_EACCES;
        else {
            rc = install_fd(RK_DRM_OPEN, RENDER, 0, 0);
            if (rc >= 0) ++opened;
        }
    } else if (nr == __lkl__NR_close) {
        rc = close_local(lookup(-1, (int)args[0]));
    } else if (nr == __lkl__NR_fstat) {
        LocalObject *file = *lookup(-1, (int)args[0]);
        if (file && !file->seed) {
            rc = rk_call(service, RK_DRM_STAT, file->id, 0, 0, NULL);
            if (!rc) rc = store_data((void *)args[1], service->stage, sizeof(struct lkl_stat));
        }
    } else handled = false;
    if (handled) *result = rc;
    pthread_mutex_unlock(&lock);
    return handled;
}

/* Linux LP64 UAPI. Both nested lengths and the enclosing argument are
 * copied through this process's checked memory operations. */
struct version_arg {
    int major, minor, patch;
    uint64_t name_len;
    char *name;
    uint64_t date_len;
    char *date;
    uint64_t desc_len;
    char *desc;
};
_Static_assert(sizeof(struct version_arg) == 64, "Linux LP64 drm_version");
static int put_string(char *dst, uint64_t *capacity, const char *src, unsigned len, unsigned limit)
{
    if (len >= limit) return -LKL_EIO;
    size_t n = *capacity < len ? *capacity : len;
    *capacity = len;
    return store_data(dst, src, n);
}

static int query_version(LocalObject *file, void *p)
{
    struct version_arg arg;
    if (load_data(&arg, p, sizeof(arg))) return -LKL_EFAULT;
    int rc = rk_call(service, RK_DRM_VERSION, file->id, 0, 0, NULL);
    if (rc) return rc;
    struct rk_version v;
    memcpy(&v, service->stage, sizeof(v));
    arg.major = v.major;
    arg.minor = v.minor;
    arg.patch = v.patch;
    if (put_string(arg.name, &arg.name_len, v.name, v.name_len, sizeof(v.name)) ||
        put_string(arg.desc, &arg.desc_len, v.desc, v.desc_len, sizeof(v.desc)) ||
        put_string(arg.date, &arg.date_len, v.date, v.date_len, sizeof(v.date))) return -LKL_EFAULT;
    ++versions;
    return store_data(p, &arg, sizeof(arg));
}

static int render_ioctl(int fd, unsigned long request, void *p)
{
    LocalObject *f = *lookup(-1, fd);
    if (!f || f->seed) return -LKL_ENOTTY;
    if (request == READY_DRM_IOWR(0, struct version_arg)) return query_version(f, p);
    if (request == DRM_IOCTL_GET_CAP) {
        struct drm_get_cap op;
        if (load_data(&op, p, sizeof(op))) return -LKL_EFAULT;
        if (op.capability != 5 /* DRM_CAP_PRIME */) return -LKL_EOPNOTSUPP;
        uint64_t value = 0;
        int rc = rk_call(service, RK_DRM_CAP_PRIME, f->id, 0, 0, &value);
        if (rc) return rc;
        op.value = value;
        ++caps;
        return store_data(p, &op, sizeof(op));
    }
    if (request == DRM_IOCTL_PRIME_FD_TO_HANDLE) {
        struct drm_prime_handle op;
        if (load_data(&op, p, sizeof(op))) return -LKL_EFAULT;
        LocalObject *source = *lookup(-1, op.fd);
        if (!source || op.flags) return -LKL_EBADF;
        uint64_t id = 0;
        int rc = rk_call(service, RK_PRIME_IMPORT, f->id, source->id, 0, &id);
        if (rc) return rc;
        rc = publish(fd, id, false);
        if (rc < 0) return rc;
        op.handle = (unsigned)rc;
        ++imports;
        return store_data(p, &op, sizeof(op));
    }
    if (request == READY_DRM_IOWR(0x2d, struct drm_prime_handle)) {
        struct drm_prime_handle op;
        if (load_data(&op, p, sizeof(op))) return -LKL_EFAULT;
        LocalObject *gem = *lookup(fd, (int)op.handle);
        if (!gem) return -LKL_ENOENT;
        int copy = install_fd(RK_PRIME_EXPORT, f->id, gem->id, op.flags);
        if (copy < 0) return copy;
        op.fd = copy;
        ++exports;
        int rc = store_data(p, &op, sizeof(op));
        if (rc) (void)close_local(lookup(-1, copy));
        return rc;
    }
    if (request == DRM_IOCTL_GEM_CLOSE) {
        struct drm_gem_close op;
        if (load_data(&op, p, sizeof(op))) return -LKL_EFAULT;
        LocalObject **cursor = lookup(fd, (int)op.handle);
        if (!*cursor) return -LKL_ENOENT;
        LocalObject *gem = *cursor;
        int rc = rk_call(service, RK_GEM_CLOSE, f->id, gem->id, 0, NULL);
        if (rc) return rc;
        *cursor = gem->next;
        free(gem);
        return 0;
    }
    return -LKL_ENOTTY;
}

int rk_elf_ioctl(int fd, unsigned long request, void *argument)
{
    if (!service || getpid() != service->pid) return -LKL_ENOTTY;
#ifdef READY_LKL_CONTROL_LAB
    /* It takes the lock itself, and leaves it while a thread waits for the GPU. */
    if (rk_amd_client && service->join.flags == RK_DISCOVER) return amd_ioctl(fd, request, argument);
#endif
    pthread_mutex_lock(&lock);
    int rc;
#ifdef READY_LKL_CONTROL_LAB
    if (service->join.flags == RK_DISCOVER) {
        rc = control_ioctl(fd, request, argument);
        note_request(fd, request, argument, rc);
    } else
#endif
    rc = render_ioctl(fd, request, argument);
    if (rc < 0) {
        ++refused;
        printf("RK_REFUSED nr=%lu size=%lu rc=%d\n", request & 255, (request >> 16) & 16383, rc);
    }
    pthread_mutex_unlock(&lock);
    return rc;
}
