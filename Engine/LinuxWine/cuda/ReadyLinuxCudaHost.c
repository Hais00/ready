// SPDX-License-Identifier: GPL-3.0-only
// The host side of the CUDA driver API of a Linux x86-64 process (ReadyLinuxCuda.h).
// It runs on the calling guest thread's own host thread, so the thread-local current
// context of libcuda follows the guest thread as it would on Linux.
#include "ReadyLinuxCudaHost.h"
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef int CUresult;
typedef uint64_t CUdeviceptr;
enum {
    CUDA_SUCCESS = 0, CUDA_ERROR_INVALID_VALUE = 1, CUDA_ERROR_OUT_OF_MEMORY = 2, CUDA_ERROR_NOT_INITIALIZED = 3,
    CUDA_ERROR_NO_DEVICE = 100, CUDA_ERROR_INVALID_HANDLE = 400, CUDA_ERROR_NOT_SUPPORTED = 801,
    CUDA_ERROR_UNKNOWN = 999,
};
enum { STAGE = 1 << 20, MOST_PARAMETERS = 256, TEXT_MOST = 64 << 20, NAME_MOST = 4096 };

static const struct ReadyLinuxCudaHost *host;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* --- the functions of libcuda ------------------------------------------------ */
static void *functions[RC_COUNT];
static const char *const names[RC_COUNT] = {
#define N(f) [RC_##f] = #f
    N(cuInit), N(cuDriverGetVersion), N(cuDeviceGetCount), N(cuDeviceGet), N(cuDeviceGetName), N(cuDeviceTotalMem_v2),
    N(cuDeviceGetAttribute), N(cuDeviceGetUuid_v2), N(cuDevicePrimaryCtxRetain), N(cuDevicePrimaryCtxRelease_v2),
    N(cuCtxCreate_v2), N(cuCtxDestroy_v2), N(cuCtxSetCurrent), N(cuCtxGetCurrent), N(cuCtxGetDevice), N(cuCtxSynchronize),
    N(cuCtxPushCurrent_v2), N(cuCtxPopCurrent_v2), N(cuMemGetInfo_v2), N(cuMemAlloc_v2), N(cuMemFree_v2),
    N(cuMemAllocHost_v2), N(cuMemFreeHost), N(cuMemsetD8_v2), N(cuMemsetD32_v2), N(cuMemcpyHtoD_v2), N(cuMemcpyDtoH_v2),
    N(cuMemcpyDtoD_v2), N(cuMemcpyHtoDAsync_v2), N(cuMemcpyDtoHAsync_v2), N(cuMemcpyDtoDAsync_v2), N(cuStreamCreate),
    N(cuStreamCreateWithPriority), N(cuStreamDestroy_v2), N(cuStreamSynchronize), N(cuStreamQuery), N(cuStreamWaitEvent),
    N(cuStreamAddCallback), N(cuLaunchHostFunc), N(cuEventCreate), N(cuEventRecord), N(cuEventSynchronize),
    N(cuEventQuery), N(cuEventElapsedTime), N(cuEventDestroy_v2), N(cuModuleLoadData), N(cuModuleGetFunction),
    N(cuModuleGetGlobal_v2), N(cuModuleUnload), N(cuFuncGetAttribute), N(cuLaunchKernel), N(cuMemAllocManaged),
    N(cuCtxGetApiVersion),
#undef N
};
static CUresult (*get_param_info)(void *, size_t, size_t *, size_t *);
static CUresult (*error_name)(CUresult, const char **), (*error_string)(CUresult, const char **);
#define F(name, type) ((type)functions[RC_##name])

static bool load(void)
{
    static int state; /* 0 not yet, 1 there, -1 not there */
    pthread_mutex_lock(&lock);
    if (!state) {
        state = -1;
        if (host && host->open && !host->open() && host->symbol) {
            state = 1;
            for (unsigned i = 1; i < RC_COUNT; ++i)
                if (names[i] && !(functions[i] = host->symbol(names[i]))) {
                    fprintf(stderr, "READY_LINUX_CUDA missing=%s\n", names[i]);
                    state = -1;
                }
            get_param_info = (CUresult (*)(void *, size_t, size_t *, size_t *))host->symbol("cuFuncGetParamInfo");
            error_name = (CUresult (*)(CUresult, const char **))host->symbol("cuGetErrorName");
            error_string = (CUresult (*)(CUresult, const char **))host->symbol("cuGetErrorString");
            if (!get_param_info || !error_name || !error_string) state = -1;
        }
        fprintf(stderr, "READY_LINUX_CUDA driver=%d pid=%d\n", state, getpid());
    }
    pthread_mutex_unlock(&lock);
    return state == 1;
}

/* --- the table of objects --------------------------------------------------------- */
typedef struct { uint64_t id; uint32_t kind; void *native; } Entry;
static Entry *entries;
static size_t used, room;
static uint64_t next_number = 1;

static uint64_t put(uint32_t kind, void *native)
{
    if (!native) return 0;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < used; ++i)
        if (entries[i].kind == kind && entries[i].native == native) { const uint64_t id = entries[i].id; pthread_mutex_unlock(&lock); return id; }
    if (used == room) {
        const size_t more = room ? room * 2 : 256;
        Entry *grown = realloc(entries, more * sizeof(*grown));
        if (!grown) { pthread_mutex_unlock(&lock); return 0; }
        entries = grown;
        room = more;
    }
    const uint64_t id = (next_number++ << 4) | kind;
    entries[used++] = (Entry){id, kind, native};
    pthread_mutex_unlock(&lock);
    return id;
}

static bool get(uint64_t id, uint32_t kind, void **native)
{
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < used; ++i)
        if (entries[i].id == id && entries[i].kind == kind) { *native = entries[i].native; pthread_mutex_unlock(&lock); return true; }
    pthread_mutex_unlock(&lock);
    return false;
}

static void drop(uint64_t id)
{
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < used; ++i)
        if (entries[i].id == id) { entries[i] = entries[--used]; break; }
    pthread_mutex_unlock(&lock);
}

/* A stream may be 0, the legacy or the per-thread one, or an object. */
static bool stream(uint64_t id, void **native)
{
    if (id == 0 || id == READY_CUDA_STREAM_LEGACY || id == READY_CUDA_STREAM_PER_THREAD) {
        *native = (void *)(uintptr_t)id;
        return true;
    }
    return get(id, RCK_STREAM, native);
}

/* --- pinned memory: the driver's pages at a guest address ----------------------------------- */
typedef struct { uint64_t guest, bytes; void *native; } Pinned;
static Pinned *pinned;
static size_t pinned_used, pinned_room;

/* The driver's address for [guest, guest + bytes) when the whole range is pinned. */
static void *pinned_at(uint64_t guest, uint64_t bytes)
{
    void *native = NULL;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < pinned_used; ++i)
        if (guest >= pinned[i].guest && bytes <= pinned[i].bytes && guest - pinned[i].guest <= pinned[i].bytes - bytes) {
            native = (char *)pinned[i].native + (guest - pinned[i].guest);
            break;
        }
    pthread_mutex_unlock(&lock);
    return native;
}

static CUresult allocate_host(uint64_t guest, uint64_t bytes)
{
    if (!host->alias || !bytes || (guest & 4095) || (bytes & 4095)) return CUDA_ERROR_INVALID_VALUE;
    void *native = NULL;
    CUresult rc = F(cuMemAllocHost_v2, CUresult (*)(void **, size_t))(&native, bytes);
    if (rc) return rc;
    if (((uintptr_t)native & 4095) || !host->alias(guest, bytes, native, 1)) {
        F(cuMemFreeHost, CUresult (*)(void *))(native);
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    pthread_mutex_lock(&lock);
    if (pinned_used == pinned_room) {
        const size_t more = pinned_room ? pinned_room * 2 : 64;
        Pinned *grown = realloc(pinned, more * sizeof(*grown));
        if (grown) { pinned = grown; pinned_room = more; }
    }
    const bool kept = pinned_used < pinned_room;
    if (kept) pinned[pinned_used++] = (Pinned){guest, bytes, native};
    pthread_mutex_unlock(&lock);
    if (!kept) {
        (void)host->alias(guest, bytes, native, 0);
        F(cuMemFreeHost, CUresult (*)(void *))(native);
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    return CUDA_SUCCESS;
}

static CUresult free_host(uint64_t guest, uint64_t *bytes)
{
    Pinned found = {0};
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < pinned_used; ++i)
        if (pinned[i].guest == guest) { found = pinned[i]; pinned[i] = pinned[--pinned_used]; break; }
    pthread_mutex_unlock(&lock);
    if (!found.native) return CUDA_ERROR_INVALID_VALUE;
    (void)host->alias(found.guest, found.bytes, found.native, 0);
    *bytes = found.bytes;
    return F(cuMemFreeHost, CUresult (*)(void *))(found.native);
}

/* --- copies with pageable guest memory ----------------------------------------------------- */
static CUresult to_device(const struct ReadyLinuxMemory *memory, CUdeviceptr to, uint64_t from, uint64_t bytes)
{
    void *direct = pinned_at(from, bytes);
    if (direct) return F(cuMemcpyHtoD_v2, CUresult (*)(CUdeviceptr, const void *, size_t))(to, direct, bytes);
    char *stage = malloc(bytes < STAGE ? (bytes ? bytes : 1) : STAGE);
    if (!stage) return CUDA_ERROR_OUT_OF_MEMORY;
    CUresult rc = CUDA_SUCCESS;
    for (uint64_t done = 0; !rc && done < bytes; ) {
        const uint64_t part = bytes - done < STAGE ? bytes - done : STAGE;
        if (memory->read(from + done, stage, part)) rc = CUDA_ERROR_INVALID_VALUE;
        else rc = F(cuMemcpyHtoD_v2, CUresult (*)(CUdeviceptr, const void *, size_t))(to + done, stage, part);
        done += part;
    }
    free(stage);
    return rc;
}

static CUresult to_guest(const struct ReadyLinuxMemory *memory, uint64_t to, CUdeviceptr from, uint64_t bytes)
{
    void *direct = pinned_at(to, bytes);
    if (direct) return F(cuMemcpyDtoH_v2, CUresult (*)(void *, CUdeviceptr, size_t))(direct, from, bytes);
    char *stage = malloc(bytes < STAGE ? (bytes ? bytes : 1) : STAGE);
    if (!stage) return CUDA_ERROR_OUT_OF_MEMORY;
    CUresult rc = CUDA_SUCCESS;
    for (uint64_t done = 0; !rc && done < bytes; ) {
        const uint64_t part = bytes - done < STAGE ? bytes - done : STAGE;
        rc = F(cuMemcpyDtoH_v2, CUresult (*)(void *, CUdeviceptr, size_t))(stage, from + done, part);
        if (!rc && memory->write(to + done, stage, part)) rc = CUDA_ERROR_INVALID_VALUE;
        done += part;
    }
    free(stage);
    return rc;
}

/* --- callbacks: queued for the guest thread that waits for them ----------------------------- */
typedef struct Ticket {
    uint64_t function, data, stream;
    int kind; /* 0 stream callback, 1 host function */
    CUresult status;
    bool queued, done;
    struct Ticket *next;
} Ticket;
static Ticket *queue_head, **queue_tail = &queue_head, *given; /* waiting to be taken; taken by a guest thread */
static pthread_cond_t queued = PTHREAD_COND_INITIALIZER, answered = PTHREAD_COND_INITIALIZER;
static unsigned waiting_guests;

static void run_in_guest(Ticket *t, CUresult status)
{
    pthread_mutex_lock(&lock);
    t->status = status;
    t->queued = true;
    *queue_tail = t;
    queue_tail = &t->next;
    pthread_cond_broadcast(&queued);
    while (!t->done) pthread_cond_wait(&answered, &lock);
    pthread_mutex_unlock(&lock);
    free(t);
}
static void stream_trampoline(void *native_stream, CUresult status, void *ticket) { (void)native_stream; run_in_guest(ticket, status); }
static void host_trampoline(void *ticket) { run_in_guest(ticket, CUDA_SUCCESS); }

static int32_t callback_wait(struct ReadyLinuxMessage *m)
{
    /* The wait is bounded. A guest thread that sits here does not see its
     * process end (exit_group): it must come back to the guest kernel now
     * and then, or the process waits for it forever. */
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += READY_CUDA_CALLBACK_IDLE_MS * 1000000L;
    until.tv_sec += until.tv_nsec / 1000000000L;
    until.tv_nsec %= 1000000000L;
    pthread_mutex_lock(&lock);
    ++waiting_guests;
    while (!queue_head) {
        if (pthread_cond_timedwait(&queued, &lock, &until) == ETIMEDOUT && !queue_head) {
            --waiting_guests;
            pthread_mutex_unlock(&lock);
            return READY_CUDA_CALLBACK_IDLE;
        }
    }
    Ticket *t = queue_head;
    queue_head = t->next;
    if (!queue_head) queue_tail = &queue_head;
    t->next = given;
    given = t;
    --waiting_guests;
    pthread_mutex_unlock(&lock);
    m->args[0] = (uint64_t)(uintptr_t)t;
    m->args[1] = t->function;
    m->args[2] = t->data;
    m->args[3] = t->stream;
    m->args[4] = (uint64_t)(int64_t)t->status;
    m->args[5] = (uint64_t)t->kind;
    return 0;
}

static int32_t callback_done(struct ReadyLinuxMessage *m)
{
    /* Only a ticket that a guest thread took and has not answered: the number is
     * compared with those records, never followed before that. */
    pthread_mutex_lock(&lock);
    Ticket **at = &given;
    while (*at && (uint64_t)(uintptr_t)*at != m->args[0]) at = &(*at)->next;
    Ticket *t = *at;
    if (t) {
        *at = t->next;
        t->done = true;
        pthread_cond_broadcast(&answered);
    }
    pthread_mutex_unlock(&lock);
    return t ? 0 : -EINVAL;
}

static CUresult add_callback(int kind, uint64_t stream_id, uint64_t function, uint64_t data, unsigned flags)
{
    void *native;
    if (!stream(stream_id, &native)) return CUDA_ERROR_INVALID_HANDLE;
    Ticket *t = calloc(1, sizeof(*t));
    if (!t) return CUDA_ERROR_OUT_OF_MEMORY;
    *t = (Ticket){.function = function, .data = data, .stream = stream_id, .kind = kind};
    const CUresult rc = kind ? F(cuLaunchHostFunc, CUresult (*)(void *, void (*)(void *), void *))(native, host_trampoline, t)
                             : F(cuStreamAddCallback, CUresult (*)(void *, void (*)(void *, CUresult, void *), void *, unsigned))(
                                   native, stream_trampoline, t, flags);
    if (rc) free(t);
    return rc;
}

/* --- modules and kernels ------------------------------------------------------------------- */
/* How many bytes the image at a guest address has: an ELF cubin, a fat binary or PTX text. */
static CUresult image_bytes(const struct ReadyLinuxMemory *memory, uint64_t at, uint64_t *bytes, bool *text)
{
    unsigned char head[64];
    *text = false;
    if (!memory->read(at, head, 16) && !memcmp(head, "\177ELF", 4)) {
        if (memory->read(at, head, 64) || head[4] != 2) return CUDA_ERROR_INVALID_VALUE; /* ELF64 only */
        uint64_t sections, programs;
        uint16_t section_size, section_count, program_size, program_count;
        memcpy(&programs, head + 32, 8);
        memcpy(&sections, head + 40, 8);
        memcpy(&program_size, head + 54, 2);
        memcpy(&program_count, head + 56, 2);
        memcpy(&section_size, head + 58, 2);
        memcpy(&section_count, head + 60, 2);
        const uint64_t a = sections + (uint64_t)section_size * section_count, b = programs + (uint64_t)program_size * program_count;
        *bytes = a > b ? a : b;
        return *bytes > 64 && *bytes <= TEXT_MOST ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
    }
    uint32_t magic;
    if (!memory->read(at, head, 16) && (memcpy(&magic, head, 4), magic == 0xba55ed50u)) {
        uint16_t header;
        uint64_t body;
        memcpy(&header, head + 6, 2);
        memcpy(&body, head + 8, 8);
        *bytes = (uint64_t)header + body;
        return *bytes > 16 && *bytes <= TEXT_MOST ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
    }
    *text = true;
    return CUDA_SUCCESS;
}

static CUresult load_module(const struct ReadyLinuxMemory *memory, uint64_t at, uint64_t *id)
{
    uint64_t bytes = 0;
    bool text;
    CUresult rc = image_bytes(memory, at, &bytes, &text);
    if (rc) return rc;
    char *image;
    if (text) {
        image = malloc(TEXT_MOST);
        if (!image) return CUDA_ERROR_OUT_OF_MEMORY;
        const int64_t length = memory->string(at, image, TEXT_MOST);
        if (length < 0 || length >= TEXT_MOST) { free(image); return CUDA_ERROR_INVALID_VALUE; }
    } else {
        image = malloc(bytes);
        if (!image) return CUDA_ERROR_OUT_OF_MEMORY;
        if (memory->read(at, image, bytes)) { free(image); return CUDA_ERROR_INVALID_VALUE; }
    }
    void *module = NULL;
    rc = F(cuModuleLoadData, CUresult (*)(void **, const void *))(&module, image);
    free(image);
    if (!rc && !(*id = put(RCK_MODULE, module))) rc = CUDA_ERROR_OUT_OF_MEMORY;
    return rc;
}

static CUresult launch(const struct ReadyLinuxMemory *memory, const uint64_t *a)
{
    void *function, *native_stream;
    if (!get(a[1], RCK_FUNCTION, &function) || !stream(a[9], &native_stream)) return CUDA_ERROR_INVALID_HANDLE;
    const uint64_t parameters = a[10], extra = a[11];
    void *values[MOST_PARAMETERS];
    unsigned char *storage = NULL;
    size_t count = 0, total = 0, sizes[MOST_PARAMETERS];
    CUresult rc = CUDA_SUCCESS;
    if (parameters) {
        /* The function says how many values it takes and how large each is. */
        for (size_t offset, size; count < MOST_PARAMETERS && !get_param_info(function, count, &offset, &size); ++count) {
            sizes[count] = size;
            total += size;
        }
        storage = malloc(total ? total : 1);
        if (!storage) return CUDA_ERROR_OUT_OF_MEMORY;
        size_t at = 0;
        for (size_t i = 0; !rc && i < count; ++i) {
            uint64_t where;
            if (memory->read(parameters + 8 * i, &where, 8) || memory->read(where, storage + at, sizes[i])) rc = CUDA_ERROR_INVALID_VALUE;
            values[i] = storage + at;
            at += sizes[i];
        }
    }
    void *native_extra[5] = {0};
    unsigned char *buffer = NULL;
    size_t buffer_bytes = 0;
    if (!rc && extra) {
        /* Only the packed buffer form: BUFFER_POINTER, BUFFER_SIZE, END. */
        uint64_t pair[2], pointer = 0;
        for (unsigned i = 0; !rc && i < 8; ++i) {
            if (memory->read(extra + 16 * i, pair, 8)) { rc = CUDA_ERROR_INVALID_VALUE; break; }
            if (pair[0] == 0) break;
            if (memory->read(extra + 16 * i + 8, pair + 1, 8)) { rc = CUDA_ERROR_INVALID_VALUE; break; }
            if (pair[0] == 1) pointer = pair[1];
            else if (pair[0] == 2) { if (memory->read(pair[1], &buffer_bytes, 8)) rc = CUDA_ERROR_INVALID_VALUE; }
            else rc = CUDA_ERROR_NOT_SUPPORTED;
        }
        if (!rc && (!pointer || !buffer_bytes || buffer_bytes > 4096)) rc = CUDA_ERROR_INVALID_VALUE;
        if (!rc && !(buffer = malloc(buffer_bytes))) rc = CUDA_ERROR_OUT_OF_MEMORY;
        if (!rc && memory->read(pointer, buffer, buffer_bytes)) rc = CUDA_ERROR_INVALID_VALUE;
        native_extra[0] = (void *)1;
        native_extra[1] = buffer;
        native_extra[2] = (void *)2;
        native_extra[3] = &buffer_bytes;
        native_extra[4] = (void *)0;
    }
    if (!rc)
        rc = F(cuLaunchKernel, CUresult (*)(void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *,
                                             void **, void **))(function, (unsigned)a[2], (unsigned)a[3], (unsigned)a[4],
                                             (unsigned)a[5], (unsigned)a[6], (unsigned)a[7], (unsigned)a[8], native_stream,
                                             parameters ? values : NULL, extra ? native_extra : NULL);
    free(storage);
    free(buffer);
    return rc;
}

/* --- one call -------------------------------------------------------------------------------- */
static CUresult call(const struct ReadyLinuxMemory *memory, uint64_t *a)
{
    uint64_t *out = a + 16;
    void *x, *y;
    switch (a[0]) {
    case RC_cuInit: return F(cuInit, CUresult (*)(unsigned))((unsigned)a[1]);
    case RC_cuDriverGetVersion: { int v = 0; CUresult rc = F(cuDriverGetVersion, CUresult (*)(int *))(&v); out[0] = (uint64_t)v; return rc; }
    case RC_cuDeviceGetCount: { int v = 0; CUresult rc = F(cuDeviceGetCount, CUresult (*)(int *))(&v); out[0] = (uint64_t)v; return rc; }
    case RC_cuDeviceGet: { int v = 0; CUresult rc = F(cuDeviceGet, CUresult (*)(int *, int))(&v, (int)a[1]); out[0] = (uint64_t)v; return rc; }
    case RC_cuDeviceGetName: {
        char name[256] = "";
        const int length = (int)a[2] < (int)sizeof(name) ? (int)a[2] : (int)sizeof(name);
        if (length <= 0) return CUDA_ERROR_INVALID_VALUE;
        CUresult rc = F(cuDeviceGetName, CUresult (*)(char *, int, int))(name, length, (int)a[3]);
        if (!rc && memory->write(a[1], name, (size_t)length)) rc = CUDA_ERROR_INVALID_VALUE;
        return rc;
    }
    case RC_cuDeviceTotalMem_v2: { size_t v = 0; CUresult rc = F(cuDeviceTotalMem_v2, CUresult (*)(size_t *, int))(&v, (int)a[1]); out[0] = v; return rc; }
    case RC_cuDeviceGetAttribute: {
        int v = 0;
        CUresult rc = F(cuDeviceGetAttribute, CUresult (*)(int *, int, int))(&v, (int)a[1], (int)a[2]);
        out[0] = (uint64_t)(int64_t)v;
        return rc;
    }
    case RC_cuDeviceGetUuid_v2: { unsigned char u[16]; CUresult rc = F(cuDeviceGetUuid_v2, CUresult (*)(void *, int))(u, (int)a[1]); memcpy(out, u, 16); return rc; }
    case RC_cuDevicePrimaryCtxRetain: {
        CUresult rc = F(cuDevicePrimaryCtxRetain, CUresult (*)(void **, int))(&x, (int)a[1]);
        if (!rc && !(out[0] = put(RCK_CONTEXT, x))) rc = CUDA_ERROR_OUT_OF_MEMORY;
        return rc;
    }
    case RC_cuDevicePrimaryCtxRelease_v2: return F(cuDevicePrimaryCtxRelease_v2, CUresult (*)(int))((int)a[1]);
    case RC_cuCtxCreate_v2: {
        CUresult rc = F(cuCtxCreate_v2, CUresult (*)(void **, unsigned, int))(&x, (unsigned)a[1], (int)a[2]);
        if (!rc && !(out[0] = put(RCK_CONTEXT, x))) rc = CUDA_ERROR_OUT_OF_MEMORY;
        return rc;
    }
    case RC_cuCtxDestroy_v2: {
        if (!get(a[1], RCK_CONTEXT, &x)) return CUDA_ERROR_INVALID_HANDLE;
        CUresult rc = F(cuCtxDestroy_v2, CUresult (*)(void *))(x);
        if (!rc) drop(a[1]);
        return rc;
    }
    case RC_cuCtxSetCurrent: case RC_cuCtxPushCurrent_v2:
        x = NULL;
        if (a[1] && !get(a[1], RCK_CONTEXT, &x)) return CUDA_ERROR_INVALID_HANDLE;
        return a[0] == RC_cuCtxSetCurrent ? F(cuCtxSetCurrent, CUresult (*)(void *))(x) : F(cuCtxPushCurrent_v2, CUresult (*)(void *))(x);
    case RC_cuCtxGetCurrent: case RC_cuCtxPopCurrent_v2: {
        x = NULL;
        CUresult rc = a[0] == RC_cuCtxGetCurrent ? F(cuCtxGetCurrent, CUresult (*)(void **))(&x) : F(cuCtxPopCurrent_v2, CUresult (*)(void **))(&x);
        out[0] = rc || !x ? 0 : put(RCK_CONTEXT, x);
        return rc;
    }
    case RC_cuCtxGetDevice: { int v = 0; CUresult rc = F(cuCtxGetDevice, CUresult (*)(int *))(&v); out[0] = (uint64_t)v; return rc; }
    case RC_cuCtxGetApiVersion: {
        unsigned v = 0;
        x = NULL;
        if (a[1] && !get(a[1], RCK_CONTEXT, &x)) return CUDA_ERROR_INVALID_HANDLE;
        CUresult rc = F(cuCtxGetApiVersion, CUresult (*)(void *, unsigned *))(x, &v);
        out[0] = v;
        return rc;
    }
    case RC_cuCtxSynchronize: return F(cuCtxSynchronize, CUresult (*)(void))();
    case RC_cuMemGetInfo_v2: { size_t f = 0, t = 0; CUresult rc = F(cuMemGetInfo_v2, CUresult (*)(size_t *, size_t *))(&f, &t); out[0] = f; out[1] = t; return rc; }
    case RC_cuMemAlloc_v2: { CUdeviceptr d = 0; CUresult rc = F(cuMemAlloc_v2, CUresult (*)(CUdeviceptr *, size_t))(&d, a[1]); out[0] = d; return rc; }
    case RC_cuMemFree_v2: return F(cuMemFree_v2, CUresult (*)(CUdeviceptr))(a[1]);
    case RC_cuMemAllocHost_v2: return allocate_host(a[2], a[1]);
    case RC_cuMemFreeHost: return free_host(a[1], &out[0]);
    /* Managed memory has CPU pages in the host's address space, which guest code cannot see,
     * and a client of the owner does not get it anyway (Docs/SHARED_LKL.md). */
    case RC_cuMemAllocManaged: return CUDA_ERROR_NOT_SUPPORTED;
    case RC_cuMemsetD8_v2: return F(cuMemsetD8_v2, CUresult (*)(CUdeviceptr, unsigned char, size_t))(a[1], (unsigned char)a[2], a[3]);
    case RC_cuMemsetD32_v2: return F(cuMemsetD32_v2, CUresult (*)(CUdeviceptr, unsigned, size_t))(a[1], (unsigned)a[2], a[3]);
    case RC_cuMemcpyHtoD_v2: return to_device(memory, a[1], a[2], a[3]);
    case RC_cuMemcpyDtoH_v2: return to_guest(memory, a[1], a[2], a[3]);
    case RC_cuMemcpyDtoD_v2: return F(cuMemcpyDtoD_v2, CUresult (*)(CUdeviceptr, CUdeviceptr, size_t))(a[1], a[2], a[3]);
    case RC_cuMemcpyHtoDAsync_v2: case RC_cuMemcpyDtoHAsync_v2: {
        if (!stream(a[4], &x)) return CUDA_ERROR_INVALID_HANDLE;
        const bool up = a[0] == RC_cuMemcpyHtoDAsync_v2;
        void *direct = up ? pinned_at(a[2], a[3]) : pinned_at(a[1], a[3]);
        if (direct)
            return up ? F(cuMemcpyHtoDAsync_v2, CUresult (*)(CUdeviceptr, const void *, size_t, void *))(a[1], direct, a[3], x)
                      : F(cuMemcpyDtoHAsync_v2, CUresult (*)(void *, CUdeviceptr, size_t, void *))(direct, a[2], a[3], x);
        /* Pageable memory: CUDA may wait for the stream and stage the copy; into pageable
         * memory the call returns once the copy has ended. */
        CUresult rc = F(cuStreamSynchronize, CUresult (*)(void *))(x);
        if (!rc) rc = up ? to_device(memory, a[1], a[2], a[3]) : to_guest(memory, a[1], a[2], a[3]);
        return rc;
    }
    case RC_cuMemcpyDtoDAsync_v2:
        if (!stream(a[4], &x)) return CUDA_ERROR_INVALID_HANDLE;
        return F(cuMemcpyDtoDAsync_v2, CUresult (*)(CUdeviceptr, CUdeviceptr, size_t, void *))(a[1], a[2], a[3], x);
    case RC_cuStreamCreate: case RC_cuStreamCreateWithPriority: {
        CUresult rc = a[0] == RC_cuStreamCreate ? F(cuStreamCreate, CUresult (*)(void **, unsigned))(&x, (unsigned)a[1])
                                                : F(cuStreamCreateWithPriority, CUresult (*)(void **, unsigned, int))(&x, (unsigned)a[1], (int)a[2]);
        if (!rc && !(out[0] = put(RCK_STREAM, x))) rc = CUDA_ERROR_OUT_OF_MEMORY;
        return rc;
    }
    case RC_cuStreamDestroy_v2: {
        if (!get(a[1], RCK_STREAM, &x)) return CUDA_ERROR_INVALID_HANDLE;
        CUresult rc = F(cuStreamDestroy_v2, CUresult (*)(void *))(x);
        if (!rc) drop(a[1]);
        return rc;
    }
    case RC_cuStreamSynchronize: case RC_cuStreamQuery:
        if (!stream(a[1], &x)) return CUDA_ERROR_INVALID_HANDLE;
        return a[0] == RC_cuStreamSynchronize ? F(cuStreamSynchronize, CUresult (*)(void *))(x) : F(cuStreamQuery, CUresult (*)(void *))(x);
    case RC_cuStreamWaitEvent:
        if (!stream(a[1], &x) || !get(a[2], RCK_EVENT, &y)) return CUDA_ERROR_INVALID_HANDLE;
        return F(cuStreamWaitEvent, CUresult (*)(void *, void *, unsigned))(x, y, (unsigned)a[3]);
    case RC_cuStreamAddCallback: return add_callback(0, a[1], a[2], a[3], (unsigned)a[4]);
    case RC_cuLaunchHostFunc: return add_callback(1, a[1], a[2], a[3], 0);
    case RC_cuEventCreate: {
        CUresult rc = F(cuEventCreate, CUresult (*)(void **, unsigned))(&x, (unsigned)a[1]);
        if (!rc && !(out[0] = put(RCK_EVENT, x))) rc = CUDA_ERROR_OUT_OF_MEMORY;
        return rc;
    }
    case RC_cuEventRecord:
        if (!get(a[1], RCK_EVENT, &x) || !stream(a[2], &y)) return CUDA_ERROR_INVALID_HANDLE;
        return F(cuEventRecord, CUresult (*)(void *, void *))(x, y);
    case RC_cuEventSynchronize: case RC_cuEventQuery:
        if (!get(a[1], RCK_EVENT, &x)) return CUDA_ERROR_INVALID_HANDLE;
        return a[0] == RC_cuEventSynchronize ? F(cuEventSynchronize, CUresult (*)(void *))(x) : F(cuEventQuery, CUresult (*)(void *))(x);
    case RC_cuEventElapsedTime: {
        float ms = 0;
        if (!get(a[1], RCK_EVENT, &x) || !get(a[2], RCK_EVENT, &y)) return CUDA_ERROR_INVALID_HANDLE;
        CUresult rc = F(cuEventElapsedTime, CUresult (*)(float *, void *, void *))(&ms, x, y);
        memcpy(out, &ms, sizeof(ms));
        return rc;
    }
    case RC_cuEventDestroy_v2: {
        if (!get(a[1], RCK_EVENT, &x)) return CUDA_ERROR_INVALID_HANDLE;
        CUresult rc = F(cuEventDestroy_v2, CUresult (*)(void *))(x);
        if (!rc) drop(a[1]);
        return rc;
    }
    case RC_cuModuleLoadData: return load_module(memory, a[1], &out[0]);
    case RC_cuModuleGetFunction: case RC_cuModuleGetGlobal_v2: {
        char name[NAME_MOST];
        if (!get(a[1], RCK_MODULE, &x)) return CUDA_ERROR_INVALID_HANDLE;
        const int64_t length = memory->string(a[2], name, sizeof(name));
        if (length <= 0 || length >= (int64_t)sizeof(name)) return CUDA_ERROR_INVALID_VALUE;
        if (a[0] == RC_cuModuleGetGlobal_v2) {
            CUdeviceptr d = 0;
            size_t bytes = 0;
            CUresult rc = F(cuModuleGetGlobal_v2, CUresult (*)(CUdeviceptr *, size_t *, void *, const char *))(&d, &bytes, x, name);
            out[0] = d;
            out[1] = bytes;
            return rc;
        }
        CUresult rc = F(cuModuleGetFunction, CUresult (*)(void **, void *, const char *))(&y, x, name);
        if (!rc && !(out[0] = put(RCK_FUNCTION, y))) rc = CUDA_ERROR_OUT_OF_MEMORY;
        return rc;
    }
    case RC_cuModuleUnload: {
        if (!get(a[1], RCK_MODULE, &x)) return CUDA_ERROR_INVALID_HANDLE;
        CUresult rc = F(cuModuleUnload, CUresult (*)(void *))(x);
        if (!rc) {
            /* The module's functions go with it. */
            drop(a[1]);
        }
        return rc;
    }
    case RC_cuFuncGetAttribute: {
        int v = 0;
        if (!get(a[2], RCK_FUNCTION, &x)) return CUDA_ERROR_INVALID_HANDLE;
        CUresult rc = F(cuFuncGetAttribute, CUresult (*)(int *, int, void *))(&v, (int)a[1], x);
        out[0] = (uint64_t)(int64_t)v;
        return rc;
    }
    case RC_cuLaunchKernel: return launch(memory, a);
    default: return CUDA_ERROR_NOT_SUPPORTED;
    }
}

int32_t ready_linux_cuda_dispatch_v1(const struct ReadyLinuxCudaHost *with, struct ReadyLinuxMessage *message,
                                     const struct ReadyLinuxMemory *memory)
{
    if (!with || !message || !memory || message->operation != READY_LINUX_CUDA) return -EINVAL;
    pthread_mutex_lock(&lock);
    if (!host) host = with;
    pthread_mutex_unlock(&lock);
    if (!load()) return READY_CUDA_NO_DRIVER;
    switch (message->value) {
    case READY_CUDA_CALL:
        if (!message->args[0] || message->args[0] >= RC_COUNT) return CUDA_ERROR_NOT_SUPPORTED;
        return call(memory, message->args);
    case READY_CUDA_CALLBACK_WAIT: return callback_wait(message);
    case READY_CUDA_CALLBACK_DONE: return callback_done(message);
    case READY_CUDA_ERROR_TEXT: {
        const char *text = NULL;
        const CUresult rc = (message->args[1] ? error_string : error_name)((CUresult)message->args[0], &text);
        if (rc || !text) return rc ? rc : CUDA_ERROR_INVALID_VALUE;
        const size_t length = strlen(text) + 1, room = message->args[3];
        if (!room) return CUDA_ERROR_INVALID_VALUE;
        return memory->write(message->args[2], text, length < room ? length : room) ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS;
    }
    default: return -EINVAL;
    }
}
