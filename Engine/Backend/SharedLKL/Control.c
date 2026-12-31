/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The same restricted control path is exercised first with an offline
 * kernel, then in the optional owner binary. This file cannot claim PCI,
 * open a display node, program a GPU, upload modules or map memory. */
#include "Control.h"
#include "Task.h"
#include "NVSession.h"
#include <lkl/linux/stat.h>
#include <lkl/linux/fcntl.h>

#include "NVScope.h"
#include "Ring.h"
#include <pthread/qos.h>

/* A timing run measures the driver, not these notes. */
static bool timing_run(void)
{
    static _Atomic int known;
    if (!known) known = getenv("READY_PATH_BENCH") || getenv("READY_SHARED_QUIET") ? 1 : 2;
    return known == 1;
}

#define fprintf(...) ((void)(timing_run() || fprintf(__VA_ARGS__)))

static File **find(Session *s, uint64_t id)
{
    File **p = &s->files;
    while (*p && (*p)->id != id) p = &(*p)->next;
    return p;
}

#include "NVSession.inc"

#include "NVScanout.inc"

static int file_close(Session *s, File **cursor)
{
    File *f = *cursor;
    if (f->node == UVM) uvm_forget(s, f);
    int rm_error = 0;
    unsigned slot;
    (void)watch_file(s, f, false, &slot); /* the last reference is ours again */
    while (f->roots) {
        unsigned status = 0;
        if (release_session(s, f, &f->roots, 0, &status) || status) {
            rm_error = -LKL_EIO;
            break;
        }
    }
    int status = (int)lkl_sys_close(f->fd);
    if (!status) ++s->worker->closed;
    while (f->roots) {
        RmClient *p = f->roots;
        f->roots = p->next;
        discard_children(s, p, p->alias);
        free(p);
    }
    *cursor = f->next;
    free(f);
    return status ? status : rm_error;
}

static int version(Session *s, File *f)
{
    if (f->node != CONTROL) return -LKL_EPERM;
    nv_ioctl_rm_api_version_t argument = {0};
    memcpy(&argument, s->worker->stage, sizeof(argument));
    if ((argument.cmd != NV_RM_API_VERSION_CMD_STRICT && argument.cmd != NV_RM_API_VERSION_CMD_RELAXED &&
         argument.cmd != NV_RM_API_VERSION_CMD_QUERY) ||
        !memchr(argument.versionString, 0, sizeof(argument.versionString))) return -LKL_EINVAL;
    ++s->worker->version_checks;
    int status = (int)lkl_sys_ioctl(f->fd, RK_CHECK_VERSION, (uintptr_t)&argument);
    memcpy(s->worker->stage, &argument, sizeof(argument));
    return status;
}

static int file_operation(Session *s, const Request *r, Reply *out)
{
    File **item = find(s, r->resource);
    File *f = *item;
    if (!f) return -LKL_EBADF;
    const bool identity = f->node >= RK_CMDLINE && f->node <= RK_CPUINFO;
    unsigned char *stage = s->worker->stage;
    struct lkl_stat st = {0};
    long count;
    switch (r->op) {
    case RK_FS_CLOSE:
        if (r->length || r->offset) return -LKL_EINVAL;
        return file_close(s, item);
    case RK_FS_FSTAT:
        if (r->length || r->offset) return -LKL_EINVAL;
        count = lkl_sys_fstat(f->fd, &st);
        if (!count) memcpy(stage, &st, sizeof(st));
        return (int)count;
    case RK_FS_READ:
    case RK_FS_WRITE:
        if (r->offset || !r->length || r->length > RK_LENGTH || f->node == CONTROL || f->node == UVM ||
            f->node == GPU) return -LKL_EINVAL;
        if (r->op == RK_FS_WRITE && !identity) return -LKL_EACCES;
        count = r->op == RK_FS_READ ? lkl_sys_read(f->fd, (char *)stage, r->length) :
                                      lkl_sys_write(f->fd, (char *)stage, r->length);
        if (count < 0) return (int)count;
        if ((uint64_t)count > r->length) return -LKL_EIO;
        out->token = (uint64_t)count;
        return 0;
    case RK_FS_SEEK:
        // Only a dma-buf already lent to this AMD session can report its
        // size. The guest kernel owns the descriptor and the true length.
        if (s->amd && f->node == RK_LENT_FILE && r->offset == LKL_SEEK_END && !r->length) {
            count = lkl_sys_lseek(f->fd, 0, LKL_SEEK_END);
            if (count < 0) return (int)count;
            out->token = (uint64_t)count;
            return 0;
        }
        if (r->offset || r->length || f->node == CONTROL || f->node == GPU || f->node == UVM) return -LKL_EINVAL;
        return (int)lkl_sys_lseek(f->fd, 0, LKL_SEEK_SET);
    case RK_FS_GETFD: case RK_FS_GETFL:
        if (r->offset || r->length) return -LKL_EINVAL;
        count = lkl_sys_fcntl(f->fd, r->op == RK_FS_GETFD ? LKL_F_GETFD : LKL_F_GETFL, 0);
        if (count < 0) return (int)count;
        out->token = (uint64_t)count;
        return 0;
    case RK_FS_SETFD:
        if (r->offset != LKL_FD_CLOEXEC || r->length) return -LKL_EINVAL;
        count = lkl_sys_fcntl(f->fd, LKL_F_SETFD, LKL_FD_CLOEXEC);
        if (!count) ++s->worker->fd_updates;
        return (int)count;
    case RK_FS_SET_NONBLOCK:
        if (r->offset != LKL_O_NONBLOCK || r->length) return -LKL_EINVAL;
        return (int)lkl_sys_fcntl(f->fd, LKL_F_SETFL, LKL_O_NONBLOCK);
    case RK_NV_VERSION:
        if (r->offset || r->length != sizeof(nv_ioctl_rm_api_version_t)) return -LKL_EINVAL;
        return version(s, f);
    case RK_NV_ALLOC_CHILD: case RK_NV_FREE_CHILD: case RK_NV_QUERY_CHILD:
    case RK_NV_HEAP_INFO: case RK_NV_RESERVE_VA: case RK_NV_ALLOC_PAGE:
    case RK_NV_EXPORT_PAGE: case RK_NV_DUP_OBJECT:
    case RK_NV_SPACE_TYPE: case RK_NV_LEND_REGISTERS: case RK_NV_RETURN_REGISTERS:
    case RK_NV_HEAP_ALLOC: case RK_NV_BIND: case RK_NV_UNBIND: case RK_NV_CONTEXT:
    case RK_NV_RENAME_VIEW:
        return child_request(s, f, r, out);
    case RK_NV_NEW_SESSION: case RK_NV_END_SESSION: case RK_NV_QUERY:
        return rm_request(s, f, r, out);
    case RK_NV_LINK_FD: {
        File *ctl = *find(s, r->offset);
        if (r->length || f->linked || !ctl || f == ctl || ctl->linked || ctl->node != CONTROL ||
            (f->node != GPU && f->node != CONTROL)) return -LKL_EINVAL;
        nv_ioctl_register_fd_t op = {.ctl_fd = ctl->fd};
        int rc = (int)lkl_sys_ioctl(f->fd, RK_NV_REGISTER, (uintptr_t)&op);
        if (!rc) { f->linked = true; f->control = ctl->id; }
        return rc;
    }
    case RK_NV_SYSTEM_ALLOC:
        return allocate_system(s, f, r, out);
    case RK_NV_EVENT_FILE: { /* asked on the file that will report the events */
        RmClient *root = own_root(s, (uint32_t)(r->offset >> 32));
        RmChild *device = root ? object_for(root, (uint32_t)r->offset) : NULL;
        if (!device || r->length > 1 || (f->node != GPU && f->node != CONTROL)) return -LKL_EBADF;
        int rc = event_file(s, f, root, device, r->length, out);
        uint64_t id;
        memcpy(&id, s->worker->stage, sizeof(id));
        File *target = *find(s, id);
        unsigned slot = 0;
        if (!rc && !out->token && target && !r->length) rc = watch_file(s, target, true, &slot);
        out->token |= (uint64_t)slot << 32;
        return rc;
    }
    case RK_NV_ATTACH_FD: {
        if (f->node != CONTROL || f->pinned_gpu || !s->identified || r->offset || r->length)
            return -LKL_EACCES;
        NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS ids;
        memcpy(&ids, stage, sizeof(ids));
        int references = rk_attach_list(&ids, s->gpu_id);
        fprintf(stderr, "RK_NV_FD references=%d active=%d\n", references, !!f->roots);
        if (references < 0) return -LKL_EACCES;
        int rc = (int)lkl_sys_ioctl(f->fd, RK_NV_ATTACH, (uintptr_t)&ids);
        if (!rc) f->pinned_gpu = true;
        return rc;
    }
    case RK_NV_NUMA: {
        if (f->node != GPU || !f->linked || r->offset || r->length) return -LKL_EACCES;
        nv_ioctl_numa_info_t op = {0};
        int rc = (int)lkl_sys_ioctl(f->fd, RK_NV_GET_NUMA, (uintptr_t)&op);
        if (rc) return rc;
        if (op.numa_mem_addr || op.numa_mem_size || op.offline_addresses.numEntries ||
            op.status != NV_IOCTL_NUMA_STATUS_DISABLED) return -LKL_EOPNOTSUPP;
        nv_ioctl_numa_info_t result = {.nid = op.nid, .status = op.status,
                                     .memblock_size = op.memblock_size, .use_auto_online = op.use_auto_online};
        memcpy(stage, &result, sizeof(result));
        return 0;
    }
    case RK_NV_WAIT_OPEN: {
        if (f->node != GPU || r->offset || r->length) return -LKL_EACCES;
        nv_ioctl_wait_open_complete_t op = {0};
        int rc = (int)lkl_sys_ioctl(f->fd, RK_NV_OPEN_DONE, (uintptr_t)&op);
        if (!rc) memcpy(stage, &op, sizeof(op));
        return rc;
    }
    case RK_NV_CARDS: {
        unsigned long query = rk_nv_cards_request(r->length);
        if (f->node != CONTROL || r->offset || !query) return -LKL_EINVAL;
        size_t entries = r->length / sizeof(nv_ioctl_card_info_t);
        nv_ioctl_card_info_t *info = calloc(entries, sizeof(*info));
        if (!info) return -LKL_ENOMEM;
        ++s->worker->card_queries;
        int status = (int)lkl_sys_ioctl(f->fd, (unsigned)query, (uintptr_t)info);
        if (!status) {
            size_t found = 0;
            for (size_t i = 0; i < entries; ++i) {
                if (info[i].valid && (info[i].pci_info.vendor_id != 0x10de || ++found != 1)) {
                    status = -LKL_EIO;
                    break;
                }
            }
            if (!status) for (size_t i = 0; i < entries; ++i) {
                rk_nv_card_identity((nv_ioctl_card_info_t *)stage + i, info + i);
                if (info[i].valid) {
                    s->identified = true;
                    s->gpu_id = info[i].gpu_id;
                    s->gpu_zero = info[i].minor_number == 0;
                }
            }
        }
        free(info);
        return status;
    }
    default: return rk_uvm_op(r->op) ? uvm_request(s, f, r, out) : -LKL_EOPNOTSUPP;
    }
}

#include "AMDSession.inc"

static int request(Session *s, const Request *r, Reply *out)
{
    RKControl *w = s->worker;
    if (r->version != RK_VERSION || r->size != sizeof(*r) || r->generation != w->join.hello.generation ||
        r->client != w->join.hello.client) return -LKL_EACCES;
    bool input = rk_uvm_op(r->op) || r->op == RK_FS_WRITE || r->op == RK_NV_VERSION || r->op == RK_NV_QUERY ||
                 r->op == RK_NV_ALLOC_CHILD || r->op == RK_NV_QUERY_CHILD || r->op == RK_NV_HEAP_INFO ||
                 r->op == RK_NV_RESERVE_VA || r->op == RK_NV_ALLOC_PAGE ||
                 r->op == RK_NV_ATTACH_FD || r->op == RK_NV_EXPORT_PAGE || r->op == RK_NV_DUP_OBJECT ||
                 r->op == RK_NV_SYSTEM_ALLOC || r->op == RK_NV_LEND_REGISTERS ||
                 (r->op >= RK_NV_HEAP_ALLOC && r->op <= RK_NV_RENAME_VIEW) || rk_scanout_input(r->op) ||
                 rk_amd_input(r->op);
    if (r->direction != (input ? TO_OWNER : FROM_OWNER)) return -LKL_EINVAL;
    if (r->op == RK_TEST_READY || r->op == RK_TEST_EXITED) {
        RKWindow *group = w->window;
        if (!group || r->resource || r->length || !r->offset || r->offset > 3) return -LKL_EINVAL;
        struct timespec limit;
        clock_gettime(CLOCK_REALTIME, &limit);
        limit.tv_sec += 50;
        int late = 0;
        pthread_mutex_lock(&group->lock);
        if (r->op == RK_TEST_READY && group->stage < r->offset) {
            group->stage = (unsigned)r->offset;
            pthread_cond_broadcast(&group->changed);
        }
        while (group->stage < r->offset && !late) late = pthread_cond_timedwait(&group->changed, &group->lock, &limit);
        pthread_mutex_unlock(&group->lock);
        return late ? -LKL_ETIMEDOUT : 0;
    }
    if (r->op == RK_NV_EVENT_PAGE) return r->resource || r->offset || r->length ? -LKL_EINVAL : event_page(s, out);
    if (r->op >= RK_SCANOUT_OPEN && r->op <= RK_PAGE_LEAVE) return scanout_request(s, r, out);
    if (r->op == RK_BYE) return r->resource || r->offset || r->length ? -LKL_EINVAL : 0;
    if (rk_amd_op(r->op)) return amd_request(s, r, out);
    if (r->op != RK_FS_STAT && r->op != RK_FS_ACCESS && r->op != RK_FS_OPEN &&
        r->op != RK_FS_CREATE_DIR && r->op != RK_QUERY_NODE) return file_operation(s, r, out);
    if (!r->resource || r->resource >= RK_END_PATH) return -LKL_EINVAL;
    unsigned node = (unsigned)r->resource;
    const bool identity = node >= RK_RUN && node <= RK_CPUINFO;
    const char *path = rk_path(node);
    if (!path) return -LKL_EINVAL;
    if (identity) ++path;
    int root = identity ? s->root : LKL_AT_FDCWD;
    if (r->op == RK_FS_CREATE_DIR) {
        if (r->length || r->offset || (node != RK_RUN && node != RK_ID)) return -LKL_EACCES;
        return (int)lkl_sys_mkdirat(root, path, 0700);
    }
    if (r->op == RK_FS_STAT || r->op == RK_QUERY_NODE) {
        if (r->length || (r->offset && r->offset != LKL_AT_SYMLINK_NOFOLLOW)) return -LKL_EINVAL;
        struct lkl_stat st = {0};
        int status = (int)lkl_sys_fstatat(root, path, &st, (int)r->offset);
        if (!status && r->op == RK_FS_STAT) memcpy(w->stage, &st, sizeof(st));
        return status;
    }
    if (r->op == RK_FS_ACCESS) {
        if (r->length || (r->offset & ~7ull)) return -LKL_EINVAL;
        return (int)lkl_sys_faccessat(root, path, (int)r->offset);
    }
    if (r->length || r->offset > INT_MAX) return -LKL_EINVAL;
    int flags = (int)r->offset;
    int common = LKL_O_CLOEXEC | LKL_O_LARGEFILE | LKL_O_NONBLOCK;
    if (node == CONTROL || node == GPU || node == UVM) {
        /* Authorize only the unique device already identified by RM.
         * No modeset, DRM primary, or register-bearing response. A UVM file
         * answers only the typed requests of NVUvm.h. */
        if (node != CONTROL && (!s->identified || !s->gpu_zero)) return -LKL_EACCES;
        if ((flags & ~common) != LKL_O_RDWR && (flags & ~common) != LKL_O_RDONLY) return -LKL_EACCES;
    } else if (node == RENDER && r->op == RK_FS_OPEN && amd_state(s)) {
        /* An AMD card: the client's own render node, AMDSession.inc. */
        if ((flags & ~common) != LKL_O_RDWR) return -LKL_EACCES;
    } else if (rk_readable_text(node)) {
        if (flags & ~common) return -LKL_EACCES;
    } else if (identity && node >= RK_CMDLINE) {
        if ((flags & ~common) != LKL_O_RDONLY &&
            (flags & ~common) != (LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC)) return -LKL_EACCES;
    } else return -LKL_EACCES;
    File *f = calloc(1, sizeof(*f));
    if (!f) return -LKL_ENOMEM;
    int fd = (int)lkl_sys_openat(root, path, flags | LKL_O_CLOEXEC, 0600);
    if (fd < 0) { free(f); return fd; }
    ++w->opened;
    f->fd = fd;
    f->node = node;
    do { f->id = token(); } while (*find(s, f->id));
    f->next = s->files;
    s->files = f;
    out->token = f->id;
    return 0;
}

static int finish(Session *s)
{
    int result = 0;
    amd_end(s); /* its events and files, before the pump stops */
    scanout_end(s);
    if (s->worker->scanout) rk_page_end(rk_scanout_pages(s->worker->scanout), s); /* before the files it names */
    end_events(s);
    if (uvm_end(s)) result = -LKL_EIO; /* before the channels and the memory it refers to */
    while (s->files) if (file_close(s, &s->files)) result = -LKL_EIO;
    if (s->worker->user && lkl_sys_setresuid((unsigned)-1, 0, (unsigned)-1)) result = -LKL_EPERM;
    if (s->root >= 0) {
        for (int i = RK_CPUINFO; i >= RK_RUN; --i) {
            long status = lkl_sys_unlinkat(s->root, rk_path(i) + 1, i <= RK_ID ? LKL_AT_REMOVEDIR : 0);
            if (status && status != -LKL_ENOENT) result = -LKL_EIO;
        }
        if (lkl_sys_close(s->root)) result = -LKL_EIO;
        if (lkl_sys_unlinkat(LKL_AT_FDCWD, s->name, LKL_AT_REMOVEDIR)) result = -LKL_EIO;
    }
    return result;
}

void *ready_lkl_control_v1(void *context)
{
    RKControl *w = context;
    if (!w || w->size != sizeof(*w) || !w->stage || w->socket < 0 ||
        w->join.flags != RK_DISCOVER || w->join.hello.version != RK_VERSION ||
        !w->join.hello.client || !w->join.hello.generation) return NULL;
    Session s = {.worker = w, .root = -1};
    RKRing *ring = rk_ring(w->stage);
    /* This thread does the work of the client thread that waits for it. */
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    int uid;
    int rc = rk_enter_task(&w->task, &uid);
    if (!rc) amd_render_for_all();
    if (!rc) {
        /* Never used twice: the kernel gives a scope its own old pages back, and
         * a process number can come round again. */
        static _Atomic uint32_t scopes;
        const uint32_t mine = ++scopes;
        for (uint32_t n = mine; n; n /= 10) ++s.scope_bytes;
        for (uint32_t n = mine, i = (uint32_t)s.scope_bytes; i--; n /= 10) s.scope[i] = (char)('0' + n % 10);
        s.scope_fd = (int)lkl_sys_open("/sys/module/lkl_export/parameters/scope", LKL_O_WRONLY | LKL_O_CLOEXEC, 0);
        w->reserve = s.scope_fd >= 0;
        /* Made while this task can still be reached by the event pump. */
        const int raw = (int)lkl_sys_eventfd2(0, LKL_O_CLOEXEC /* EFD_CLOEXEC */);
        s.kick = raw < 0 ? raw : (int)lkl_sys_fcntl((unsigned)raw, LKL_F_DUPFD_CLOEXEC, 3); /* 0 means none */
        if (raw >= 0) (void)lkl_sys_close((unsigned)raw);
        memcpy(s.name, "/rk-", 4);
        for (unsigned i = 0; i < 16; ++i)
            s.name[4 + i] = "0123456789abcdef"[(w->join.hello.client >> (4 * i)) & 15];
        rc = (int)lkl_sys_mkdir(s.name, 0700);
        if (!rc) {
            s.root = (int)lkl_sys_open(s.name, LKL_O_RDONLY | LKL_O_DIRECTORY | LKL_O_CLOEXEC, 0);
            if (s.root < 0) {
                rc = s.root;
                (void)lkl_sys_unlinkat(LKL_AT_FDCWD, s.name, LKL_AT_REMOVEDIR);
            } else {
                /* An ordinary Linux user, a different one for each client. The
                 * driver then refuses what it refuses to any application. The
                 * saved identity only serves to remove the directory. */
                const unsigned user = 100000u + (unsigned)w->task;
                rc = (int)lkl_sys_fchown((unsigned)s.root, user, user);
                if (!rc) rc = (int)lkl_sys_setgroups(0, NULL);
                if (!rc) rc = (int)lkl_sys_setresgid(user, user, user);
                if (!rc) rc = (int)lkl_sys_setresuid(user, user, 0);
                if (!rc && (lkl_sys_geteuid() != (long)user || lkl_sys_getuid() != (long)user)) rc = -LKL_EPERM;
                w->user = user;
            }
        }
    }
    uint64_t noted = 0;
    while (!rc) {
        /* An idle client may stay idle. Only a closed one ends the session. */
        int waited;
        for (;;) {
            waited = rk_ring_wait(w->socket, &ring->asked, (uint32_t)(w->requests + 1), &ring->owner_sleeps, RK_LINGER_NS);
            if (waited <= 0) break;
            return_windows(&s, UINT_MAX);
        }
        if (waited) { rc = -LKL_EPIPE; break; }
        Request r;
        rk_ring_take(&r, ring);
        if (w->requests == UINT64_MAX || r.serial != ++w->requests) { rc = -LKL_EPROTO; break; }
        return_windows(&s, 4);
        Reply answer = {.version = RK_VERSION, .size = sizeof(answer),
                        .generation = w->join.hello.generation, .serial = r.serial};
        const uint64_t began = rk_now();
        answer.status = request(&s, &r, &answer);
        const uint64_t spent = rk_now() - began;
        if (spent > 50000000 && began - noted > 250000000) { /* also in a quiet run: others may have waited for it */
            noted = began;
            (void)(fprintf)(stderr, "RK_SLOW_REQUEST task=%d rank=%u op=%u detail=%#llx ms=%.1f status=%d\n", w->task, w->scanout_rank,
                            r.op, r.op == RK_NV_QUERY_CHILD || r.op == RK_NV_QUERY ? r.length : 0, (double)spent / 1e6, answer.status);
        }
        if (answer.status) ++w->denied;
        ring->reply = answer;
        if (!rk_ring_post(w->socket, &ring->answered, (uint32_t)w->requests, &ring->client_sleeps)) { rc = -LKL_EPIPE; break; }
        if (r.op == RK_BYE && !answer.status) break;
    }
    int result = finish(&s);
    if (w->reserve) (void)lkl_sys_close((unsigned)s.scope_fd);
    if (w->window) {
        abandon_windows(&s);
        pthread_mutex_lock(&w->window->lock);
        w->ended = true;
        pthread_cond_broadcast(&w->window->changed);
        shutdown(w->socket, SHUT_RDWR);
        while (!windows_proved(&s)) pthread_cond_wait(&w->window->changed, &w->window->lock);
        pthread_mutex_unlock(&w->window->lock);
        if (end_custody(&s) && !result) result = -LKL_EIO;
    }
    w->result = rc ? rc : result;
    shutdown(w->socket, SHUT_RDWR);
    return w;
}

/* Private headless build only. Summarize the public UAPI shapes of the
 * local owner as a reference. Never emit handles, pointers or contents. */
void ready_lkl_note_ioctl(unsigned long request, const void *argument)
{
    if (timing_run()) return;
    if (((request >> 8) & 255) != NV_IOCTL_MAGIC || !argument) return;
    struct Shape {
        uint32_t number, bytes, kind, cmd, params, flags, nested, rights, parent;
    };
    static struct Shape seen[2048];
    static unsigned used;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    struct Shape shape = {(unsigned)request & 255u, (unsigned)(request >> 16) & 16383u, 0, 0, 0, 0, 0, 0, 0};
    if (request == RK_NV_OPEN64) {
        NVOS64_PARAMETERS item;
        memcpy(&item, argument, sizeof(item));
        shape.kind = item.hClass;
        shape.params = item.paramsSize;
        shape.flags = item.flags;
        shape.nested = !!item.pAllocParms;
        shape.rights = !!item.pRightsRequested;
        shape.parent = !!item.hObjectParent;
    } else if (request == RK_NV_OPEN21) {
        NVOS21_PARAMETERS item;
        memcpy(&item, argument, sizeof(item));
        shape.kind = item.hClass;
        shape.params = item.paramsSize;
        shape.nested = !!item.pAllocParms;
        shape.parent = !!item.hObjectParent;
    } else if (request == RK_NV_CONTROL) {
        NVOS54_PARAMETERS item;
        memcpy(&item, argument, sizeof(item));
        shape.cmd = item.cmd;
        shape.params = item.paramsSize;
        shape.flags = item.flags;
        shape.nested = !!item.params;
        shape.parent = item.hClient != item.hObject;
    }
    pthread_mutex_lock(&lock);
    unsigned i = 0;
    while (i < used && memcmp(seen + i, &shape, sizeof(shape))) ++i;
    if (i == used && used < sizeof(seen) / sizeof(*seen)) {
        seen[used++] = shape;
        fprintf(stderr, "RK_OWNER_UAPI index=%u nr=%u bytes=%u kind=%u command=%u params=%u "
                "flags=%u nested=%u rights=%u child=%u\n", i, shape.number, shape.bytes, shape.kind,
                shape.cmd, shape.params, shape.flags, shape.nested, shape.rights, shape.parent);
    }
    pthread_mutex_unlock(&lock);
}

/* Correlate successful user-mode control allocations with map requests in
 * the working owner. Only class and lengths are logged, never addresses.
 * The record is observational, separate from the grant table. */
void ready_lkl_note_result(unsigned long request, const void *argument)
{
    if (timing_run()) return;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static NvHandle last_client, last_object;
    if (!argument || ((request >> 8) & 255) != NV_IOCTL_MAGIC) return;
    if (request == RK_NV_OPEN64) {
        const NVOS64_PARAMETERS *arg = argument;
        if (arg->status || rk_family(arg->hClass) != VOLTA_USERMODE_A || !arg->hObjectNew) return;
        pthread_mutex_lock(&lock);
        last_client = arg->hRoot;
        last_object = arg->hObjectNew;
        pthread_mutex_unlock(&lock);
    } else if (request == RK_NV_CLOSE) {
        const NVOS00_PARAMETERS *arg = argument;
        pthread_mutex_lock(&lock);
        if (!arg->status && arg->hRoot == last_client &&
            (arg->hObjectOld == last_object || arg->hObjectOld == last_client))
            last_client = last_object = 0;
        pthread_mutex_unlock(&lock);
    } else if (request == RK_NV_SYSTEM) {
        const nv_ioctl_nvos02_parameters_with_fd *v = argument;
        if (v->params.status || v->params.limit == UINT64_MAX) return;
        fprintf(stderr, "RK_OWNER_MEMORY kind=%u flags=%u bytes=%llu cpu_address=%u file=%d\n",
                v->params.hClass, v->params.flags, (unsigned long long)v->params.limit + 1,
                !!v->params.pMemory, v->fd >= 0);
    } else if (request == RK_NV_MAP) {
        const nv_ioctl_nvos33_parameters_with_fd *v = argument;
        if (v->params.status) return;
        /* Totals only: how many views a real program asks for, and how large. */
        static _Atomic uint64_t views, bytes, largest;
        const uint64_t length = v->params.length, count = ++views;
        bytes += length;
        uint64_t most = largest;
        while (length > most && !atomic_compare_exchange_weak(&largest, &most, length)) {}
        if (length > most || !(count & (count - 1)))
            fprintf(stderr, "RK_OWNER_VIEWS count=%llu bytes=%llu largest=%llu\n", count, (uint64_t)bytes, (uint64_t)largest);
        pthread_mutex_lock(&lock);
        bool match = last_object && last_client == v->params.hClient && last_object == v->params.hMemory;
        pthread_mutex_unlock(&lock);
        if (match)
            fprintf(stderr, "RK_OWNER_USERMODE kind=%u bytes=%llu expected=%u\n", VOLTA_USERMODE_A,
                    (unsigned long long)v->params.length, NVC361_NV_USERMODE__SIZE);
    }
}
