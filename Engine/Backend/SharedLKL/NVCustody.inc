/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * CPU views of video memory. RM gives out windows of one PCI BAR and uses a
 * window again as soon as its mapping ends, while a Darwin client could still
 * hold the old view. So the owner maps a duplicate of the memory under its own
 * RM root and keeps it: neither the window nor the memory behind it can serve
 * anybody else until a proof (Window.h) says that no view of it is left. */
#include <lkl/linux/mman.h>
#include <mach/mach_vm.h>

typedef struct Custody {
    RKHeld held;
    RmChild *object; /* whose memory it shows, NULL when that is gone */
    uint64_t address, linear;
    NvHandle copy;
    bool mapped, stuck;
    int fd;
    struct Custody *next;
} Custody;

static int custody_root(Session *s)
{
    if (s->custody_fd > 0) return 0;
    int fd = (int)lkl_sys_open(rk_path(CONTROL), LKL_O_RDWR | LKL_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    NVOS64_PARAMETERS root = {.hClass = NV01_ROOT_CLIENT};
    int rc = (int)lkl_sys_ioctl(fd, RK_NV_OPEN64, (uintptr_t)&root);
    NV0080_ALLOC_PARAMETERS where = {.deviceId = s->device_instance};
    NVOS64_PARAMETERS device = {.hRoot = root.hObjectNew, .hObjectParent = root.hObjectNew, .hClass = NV01_DEVICE_0,
                                .pAllocParms = (NvP64)(uintptr_t)&where, .paramsSize = sizeof(where)};
    if (!rc && !root.status) rc = (int)lkl_sys_ioctl(fd, RK_NV_OPEN64, (uintptr_t)&device);
    if (rc || root.status || device.status || !device.hObjectNew) {
        fprintf(stderr, "RK_CUSTODY_FAILED status=%d root=%u device=%u\n", rc, root.status, device.status);
        (void)lkl_sys_close((unsigned)fd);
        return rc ? rc : -LKL_EACCES;
    }
    s->custody_fd = fd;
    s->custody_client = root.hObjectNew;
    s->custody_device = device.hObjectNew;
    return 0;
}

/* The order of any Linux client: the mapping, RM's record of it, the memory, the
 * file. What RM refuses stays and ends with the owner's root for this client. */
static int close_window(Session *s, Custody *c)
{
    rk_window_move(s->worker->window, true);
    const long unmapped = c->address ? lkl_sys_munmap((long)c->address, c->held.bytes) : 0;
    rk_window_move(s->worker->window, false);
    if (unmapped) return -LKL_EIO;
    c->address = 0;
    if (c->mapped) {
        NVOS34_PARAMETERS undo = {.hClient = s->custody_client, .hDevice = s->custody_device, .hMemory = c->copy,
                                  .pLinearAddress = (NvP64)(uintptr_t)c->linear};
        if (lkl_sys_ioctl((unsigned)s->custody_fd, RK_NV_UNMAP, (uintptr_t)&undo) || undo.status) return -LKL_EIO;
        c->mapped = false;
    }
    if (c->copy) {
        NVOS00_PARAMETERS drop = {.hRoot = s->custody_client, .hObjectParent = s->custody_device, .hObjectOld = c->copy};
        if (lkl_sys_ioctl((unsigned)s->custody_fd, RK_NV_CLOSE, (uintptr_t)&drop) || drop.status) return -LKL_EIO;
        c->copy = 0;
    }
    return 0;
}

static void drop_window(Session *s, Custody *c)
{
    RKWindow *window = s->worker->window;
    pthread_mutex_lock(&window->lock);
    rk_held_drop(window, &c->held);
    pthread_mutex_unlock(&window->lock);
    if (c->object) c->object->custody = NULL;
    free(c->held.runs);
    free(c);
}

/* Windows proved since the last call go back to RM, at most as many as `most`:
 * this runs between two requests of a program that waits. */
static void return_windows(Session *s, unsigned most)
{
    RKWindow *window = s->worker->window;
    if (!window || !window->free) return;
    for (Custody **at = &s->custody; *at && most;) {
        Custody *c = *at;
        pthread_mutex_lock(&window->lock);
        const bool proved = c->held.state == RK_HELD_FREE;
        pthread_mutex_unlock(&window->lock);
        if (!proved || c->stuck) { at = &c->next; continue; }
        --most;
        if (close_window(s, c)) {
            fprintf(stderr, "RK_CUSTODY_STUCK bytes=%llu\n", c->held.bytes);
            c->stuck = true;
            at = &c->next;
            continue;
        }
        (void)lkl_sys_close((unsigned)c->fd);
        *at = c->next;
        ++s->worker->recycled;
        drop_window(s, c);
    }
}

static void hold_window(Session *s, Custody *c, RKHeldState state)
{
    RKWindow *window = s->worker->window;
    pthread_mutex_lock(&window->lock);
    rk_held_set(window, &c->held, state, false);
    pthread_mutex_unlock(&window->lock);
}

/* The client's object is gone. */
static void orphan_window(Session *s, RmChild *object)
{
    Custody *c = object->custody;
    if (!c) return;
    object->custody = NULL;
    c->object = NULL;
    hold_window(s, c, RK_HELD_BACK);
}

/* Short of windows or video memory: ask for a proof now and wait for it and for what
 * ended clients then give back. True when it is worth asking RM once more. */
static bool press(Session *s)
{
    enum { WAIT_S = 1, AGAIN_S = 5 };
    RKWindow *window = s->worker->window;
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += WAIT_S;
    pthread_mutex_lock(&window->lock);
    bool any = window->back != 0;
    for (const Custody *c = s->custody; c && !any; c = c->next) any = c->held.state == RK_HELD_IDLE;
    /* While the copy of a crashed client lasts nothing can be proved. Wait for that once. */
    any = any && window->service && (!window->refused || rk_now() - window->refused > AGAIN_S * UINT64_C(1000000000));
    if (any) window->pressed = true;
    pthread_cond_broadcast(&window->changed);
    int late = 0;
    while (any && window->pressed && !late) late = pthread_cond_timedwait(&window->changed, &window->lock, &limit);
    for (bool left = any; left && !late;) {
        left = false;
        for (const RKHeld *h = window->held; h && !left; h = h->next) left = h->ended && h->state == RK_HELD_FREE;
        if (left) late = pthread_cond_timedwait(&window->changed, &window->lock, &limit);
    }
    const bool done = any && !window->pressed;
    if (any) window->refused = done ? 0 : rk_now();
    pthread_mutex_unlock(&window->lock);
    if (done) return_windows(s, UINT_MAX);
    return done;
}

static int make_window(Session *s, RmClient *root, RmChild *object, uint64_t bytes, uint32_t flags, uint32_t *status,
                       Custody **out)
{
    Custody *c = calloc(1, sizeof(*c));
    if (!c) return -LKL_ENOMEM;
    *c = (Custody){.held.bytes = bytes, .fd = (int)lkl_sys_open(rk_path(GPU), LKL_O_RDWR | LKL_O_CLOEXEC, 0)};
    int rc;
    if (c->fd < 0) { rc = c->fd; free(c); return rc; }
    NVOS55_PARAMETERS dup = {.hClient = s->custody_client, .hParent = s->custody_device,
                             .hClientSrc = root->handle, .hObjectSrc = object->handle};
    rc = (int)lkl_sys_ioctl(s->custody_fd, RK_NV_DUP, (uintptr_t)&dup);
    *status = dup.status;
    if (!rc && !*status) c->copy = dup.hObject;
    nv_ioctl_nvos33_parameters_with_fd map = {
        .params = {.hClient = s->custody_client, .hDevice = s->custody_device, .hMemory = dup.hObject,
                   .length = bytes, .flags = flags}, .fd = c->fd};
    if (!rc && !*status) {
        rc = (int)lkl_sys_ioctl(s->custody_fd, RK_NV_MAP, (uintptr_t)&map);
        *status = map.params.status;
    }
    if (!rc && !*status) {
        c->mapped = true;
        c->linear = (uint64_t)(uintptr_t)map.params.pLinearAddress;
        rk_window_move(s->worker->window, true);
        long vma = c->linear & 65535 ? -LKL_EOPNOTSUPP :
            lkl_sys_mmap_pgoff(0, bytes, LKL_PROT_READ | LKL_PROT_WRITE, LKL_MAP_SHARED | LKL_MAP_POPULATE, c->fd, 0);
        rk_window_move(s->worker->window, false);
        if (vma < 0 && vma >= -4095) rc = (int)vma;
        else c->address = (uint64_t)vma;
    }
    c->next = s->custody;
    s->custody = c;
    if (rc || *status) {
        /* Nobody has seen it. With a service it goes back at the next request. */
        fprintf(stderr, "RK_CUSTODY_REFUSED bytes=%llu status=%d rm_status=%u\n", bytes, rc, *status);
        hold_window(s, c, RK_HELD_FREE);
        return rc;
    }
    c->object = object;
    object->custody = c;
    *out = c;
    return 0;
}

static int take_custody(Session *s, RmClient *root, RmChild *object, uint64_t bytes, uint32_t flags, uint32_t *status,
                        Custody **out)
{
    RKWindow *window = s->worker->window;
    Custody *c = object->custody;
    if (c) {
        pthread_mutex_lock(&window->lock);
        /* From here on a proof leaves it alone. */
        const bool again = c->held.state == RK_HELD_IDLE && c->held.bytes >= bytes;
        if (again) rk_held_set(window, &c->held, RK_HELD_LENT, false);
        pthread_mutex_unlock(&window->lock);
        if (again) { *out = c; return 0; }
        if (c->held.state == RK_HELD_FREE) return_windows(s, UINT_MAX); /* the old one first, then another */
        orphan_window(s, object); /* too short, or RM did not take it back */
    }
    int rc = custody_root(s);
    if (rc) return rc;
    pthread_mutex_lock(&window->lock);
    const bool full = window->service && window->back_bytes + bytes > RK_BACK_MOST;
    pthread_mutex_unlock(&window->lock);
    if (full && !press(s)) { *status = NV_ERR_INSUFFICIENT_RESOURCES; return 0; }
    rc = make_window(s, root, object, bytes, flags, status, out);
    if (!rc && *status && press(s)) {
        *status = 0;
        rc = make_window(s, root, object, bytes, flags, status, out);
    }
    return rc;
}

/* Where a window lies in the BAR, in pieces that can be scattered over it, and the
 * owner's addresses of the part to lend. The record always has the whole window. */
static int locate(const RKWindow *window, Custody *c, uint64_t length, RKRun runs[RK_RUNS], unsigned *count, uint64_t *bar)
{
    RKRun at[RK_RUNS];
    unsigned pieces = 0;
    uint64_t last = 0;
    *count = 0;
    *bar = 0;
    for (uint64_t done = 0; done < c->held.bytes; done += 65536) {
        uint64_t object, offset;
        if (!rk_object_at(c->address + done, 65536, &object, &offset) || (*bar && object != *bar) ||
            (window->object && window->object != object)) return -LKL_EACCES;
        const bool next = !pieces || offset != last;
        if (next && pieces == RK_RUNS) return -LKL_E2BIG;
        if (next) at[pieces++] = (RKRun){offset, 0};
        at[pieces - 1].bytes += 65536;
        if (done < length) {
            if (next) runs[(*count)++] = (RKRun){c->address + done, 0};
            runs[*count - 1].bytes += 65536;
        }
        *bar = object;
        last = offset + 65536;
    }
    RKRun *kept = malloc(pieces * sizeof(*kept));
    if (!kept) return -LKL_ENOMEM;
    memcpy(kept, at, pieces * sizeof(*kept));
    free(c->held.runs);
    c->held.runs = kept;
    c->held.count = pieces;
    return 0;
}

static int lend_window(Session *s, RmClient *root, RmChild *object, RKMap op, uint64_t length, Reply *out)
{
    RKWindow *window = s->worker->window;
    /* Whole kernel pages only, or the view would reach a neighbour's window. A shorter
     * request is rounded up: RM maps those pages only when the buffer has them (every
     * buffer in video memory is whole pages, allocate_heap), and refuses otherwise. */
    const uint64_t asked = length;
    length = rk_view_bytes(length);
    if (!window || !length || length > 256u << 20) return -LKL_EOPNOTSUPP;
    mach_port_t reply;
    if (rk_request_take(s->worker->grants, &s->worker->peer, op.nonce, &reply)) return -LKL_EACCES;
    uint32_t status = 0;
    Custody *held = NULL;
    int rc = take_custody(s, root, object, length, op.flags, &status, &held);
    out->token = (uint64_t)status << 32;
    if (rc || status) { rk_request_refuse(&reply); return rc; }
    const bool writable = (op.flags & 3) != NVOS33_FLAGS_ACCESS_READ_ONLY;
    pthread_mutex_lock(&window->lock);
    /* The first loan counts the references. No view may come or go meanwhile. */
    while (!window->object && window->moving) pthread_cond_wait(&window->changed, &window->lock);
    RKRun runs[RK_RUNS];
    unsigned count = 0;
    uint64_t bar = 0;
    rc = locate(window, held, length, runs, &count, &bar);
    if (!rc && !window->object) {
        mach_vm_address_t view = 0;
        vm_prot_t now, most;
        if (mach_vm_remap(mach_task_self(), &view, RK_RANGE_PAGE, 0, VM_FLAGS_ANYWHERE, mach_task_self(), held->address,
                          FALSE, &now, &most, VM_INHERIT_NONE)) rc = -LKL_ENOMEM;
        else if (!rk_outside_references((void *)(uintptr_t)view, bar, &window->constant)) {
            (void)mach_vm_deallocate(mach_task_self(), view, RK_RANGE_PAGE);
            rc = -LKL_EACCES;
        } else {
            window->alias = (void *)(uintptr_t)view;
            window->object = bar;
        }
    }
    const int lent = rc ? 0 : rk_runs_answer(runs, count, &reply, op.nonce, writable);
    if (lent) rc = -LKL_EACCES;
    if (!rc) ++window->lent;
    /* A loan that failed can still have left a right somewhere. */
    rk_held_set(window, &held->held, rc ? RK_HELD_BACK : RK_HELD_LENT, false);
    pthread_mutex_unlock(&window->lock);
    rk_request_refuse(&reply);
    fprintf(stderr, "RK_WINDOW_LENT bytes=%llu asked=%llu writable=%d runs=%u mach=%d status=%d\n", length, asked, writable, count,
            lent, rc);
    if (rc) { held->object = NULL; object->custody = NULL; return rc; }
    object->linear = 0;
    do { object->view = arc4random() & ~65535u; } while (!object->view);
    op.writable = writable;
    memcpy(s->worker->stage, &op, sizeof(op));
    out->token |= object->view;
    return 0;
}

/* The session is over: nobody will ask for its windows again. */
static void abandon_windows(Session *s)
{
    RKWindow *window = s->worker->window;
    pthread_mutex_lock(&window->lock);
    for (Custody *c = s->custody; c; c = c->next)
        rk_held_set(window, &c->held, c->held.state == RK_HELD_FREE ? RK_HELD_FREE : RK_HELD_BACK, true);
    pthread_mutex_unlock(&window->lock);
}

/* With the window's lock. */
static bool windows_proved(const Session *s)
{
    if (s->worker->window->open) return true;
    for (const Custody *c = s->custody; c; c = c->next) if (c->held.state != RK_HELD_FREE) return false;
    return true;
}

/* Only with the proof for every window of this session. */
static int end_custody(Session *s)
{
    int result = 0;
    if (s->custody) rk_window_move(s->worker->window, true);
    for (Custody *c = s->custody; c; c = c->next) {
        if (c->address && lkl_sys_munmap((long)c->address, c->held.bytes)) result = -LKL_EIO;
        c->address = 0;
    }
    if (s->custody) rk_window_move(s->worker->window, false);
    if (s->custody_fd > 0) {
        /* The root goes before the files, so RM never sees a file without its map. */
        NVOS00_PARAMETERS root = {.hRoot = s->custody_client, .hObjectOld = s->custody_client};
        if (lkl_sys_ioctl(s->custody_fd, RK_NV_CLOSE, (uintptr_t)&root) || root.status) result = -LKL_EIO;
        if (lkl_sys_close((unsigned)s->custody_fd)) result = -LKL_EIO;
        s->custody_fd = 0;
    }
    while (s->custody) {
        Custody *c = s->custody;
        s->custody = c->next;
        if (lkl_sys_close((unsigned)c->fd)) result = -LKL_EIO;
        drop_window(s, c);
    }
    return result;
}
