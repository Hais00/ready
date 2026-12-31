/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "lab_lkl.h"
#include <string.h>

enum { FIONREAD_LINUX = 0x541b, TASKS = 192 };
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static struct { int event, cancel; long pid, uid, tid; uint8_t *page; bool ready; } owner;
static uint64_t handoff_ns, signal_time;
static void *cross_task(void *opaque)
{
    assert(lkl_sys_getpid() == owner.pid && lkl_sys_gettid() != owner.tid && lkl_sys_getuid() == owner.uid);
    assert(*owner.page == 0x4a);
    *owner.page = 0x52;
    long copy = lkl_sys_dup(owner.event);
    assert(copy >= 0);
    pthread_mutex_lock(&gate);
    owner.ready = true;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&gate);
    struct lkl_pollfd fds[2] = {{(int)copy, LKL_POLLIN, 0}, {owner.cancel, LKL_POLLIN, 0}};
    assert(lkl_sys_poll(fds, 2, 5000) == 1);
    uint64_t end = ticks();
    unsigned active = opaque ? 1 : 0;
    assert(fds[active].revents == LKL_POLLIN);
    uint64_t value = 0;
    assert(lkl_sys_read(fds[active].fd, (char *)&value, 8) == 8 && value == 31);
    assert(lkl_sys_close((unsigned)copy) == 0);
    pthread_mutex_lock(&gate);
    assert(end > signal_time);
    handoff_ns = end - signal_time;
    pthread_mutex_unlock(&gate);
    return NULL;
}

static void isolation(void)
{
    int root = lkl_sys_open("/", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
    assert(root >= 0);
    assert(!lkl_sys_close(root));
    owner.pid = lkl_sys_getpid();
    owner.tid = lkl_sys_gettid();
    owner.uid = lkl_sys_getuid();
    owner.event = lkl_sys_eventfd2(0, LKL_O_NONBLOCK | LKL_O_CLOEXEC);
    owner.cancel = lkl_sys_eventfd2(0, LKL_O_NONBLOCK | LKL_O_CLOEXEC);
    assert(owner.event >= 0 && owner.cancel >= 0 && owner.event != owner.cancel);
    owner.page = (void *)lkl_sys_mmap_pgoff(0, LAB_PAGE, LKL_PROT_READ | LKL_PROT_WRITE,
        LKL_MAP_PRIVATE | LKL_MAP_ANONYMOUS | LKL_MAP_POPULATE, -1, 0);
    assert((uintptr_t)owner.page >= LAB_USER && (uintptr_t)owner.page <= LAB_KERNEL - LAB_PAGE);
    for (unsigned cancel = 0; cancel < 2; ++cancel) {
        owner.ready = false;
        *owner.page = 0x4a;
        pthread_t thread;
        assert(!pthread_create(&thread, NULL, cross_task, cancel ? &owner : NULL));
        pthread_mutex_lock(&gate);
        while (!owner.ready) pthread_cond_wait(&cv, &gate);
        pthread_mutex_unlock(&gate);
        // Let the poll block. The peer must make progress using the same LKL CPU.
        struct timespec delay = {0, 10000000};
        nanosleep(&delay, NULL);
        uint64_t value = 31;
        pthread_mutex_lock(&gate);
        signal_time = ticks();
        pthread_mutex_unlock(&gate);
        assert(lkl_sys_write(cancel ? owner.cancel : owner.event, (char *)&value, 8) == 8);
        assert(!pthread_join(thread, NULL));
        assert(*owner.page == 0x52);
        printf("HANDOFF cancel=%u wake_ns=%llu same_pid=1 same_uid=1 same_vm=1 same_files=1 different_tid=1\n",
               cancel, handoff_ns);
    }
    assert(!lkl_sys_munmap((long)owner.page, LAB_PAGE));
    assert(!lkl_sys_close(owner.event));
    int reused = lkl_sys_eventfd2(0, LKL_O_NONBLOCK);
    assert(reused == owner.event && !lkl_sys_close(reused));
    assert(!lkl_sys_close(owner.cancel));
}

static int order(const void *x, const void *y)
{
    uintptr_t a = *(const uintptr_t *)x, b = *(const uintptr_t *)y;
    return (a > b) - (a < b);
}
static void virtual_window(void)
{
    uintptr_t slots[TASKS];
    const uint64_t span = 4 * LAB_MIB;
    for (unsigned i = 0; i < TASKS; ++i) {
        long a = lkl_sys_mmap_pgoff(0, span, LKL_PROT_NONE,
                    LKL_MAP_PRIVATE | LKL_MAP_ANONYMOUS | LKL_MAP_NORESERVE, -1, 0);
        assert((uintptr_t)a >= LAB_USER && (uintptr_t)a <= LAB_KERNEL - span && !(a % LAB_PAGE));
        slots[i] = (uintptr_t)a;
    }
    qsort(slots, TASKS, sizeof(*slots), order);
    for (unsigned phase = 0; phase < 3; ++phase) {
        uint64_t cursor = LAB_USER, occupied = 0, largest = 0, holes = 0;
        for (unsigned i = 0; i <= TASKS; ++i) {
            if (i < TASKS && !slots[i]) continue;
            uint64_t next = i < TASKS ? slots[i] : LAB_KERNEL;
            assert(next >= cursor);
            if (next != cursor) ++holes;
            if (next - cursor > largest) largest = next - cursor;
            if (i < TASKS) { occupied += span; cursor = next + span; }
        }
        printf("VA phase=%u window=%llu occupied=%llu largest_gap=%llu gaps=%llu\n",
               phase, LAB_KERNEL - LAB_USER, occupied, largest, holes);
        if (phase < 2) for (unsigned i = phase; i < TASKS; i += 2) {
            assert(!lkl_sys_munmap(slots[i], span));
            slots[i] = 0;
        }
    }
}

enum { IDENTITY, POLL, PIPE_IOCTL, CLASSES };
typedef struct { uint64_t count, wait, residence, peak; } Timer;
typedef struct {
    Timer classes[CLASSES];
    uint64_t steps, elapsed, downs, ups, blocked, cpu;
} Worker;
static unsigned arrived, warmed, clients, cached;
static uint64_t warm_ns, duration_ns;
static bool released;
static uint64_t thread_time(void)
{
    struct timespec value;
    assert(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value));
    return (uint64_t)value.tv_sec * UINT64_C(1000000000) + value.tv_nsec;
}
static long track(int group, long result, Worker *w)
{
    uint64_t end = ticks();
    watching = false;
    assert(admitted >= call_start && end >= admitted);
    Timer *t = &w->classes[group];
    t->count++;
    t->wait += admitted - call_start;
    t->residence += end - admitted;
    if (admitted - call_start > t->peak) t->peak = admitted - call_start;
    return result;
}
#define MEASURE(group, fn) (admitted = 0, watching = true, call_start = ticks(), track(group, (fn), w))
static void *bench(void *data)
{
    Worker *w = data;
    int fds[2];
    assert(!lkl_sys_pipe2(fds, LKL_O_NONBLOCK));
    int signals[8];
    struct lkl_pollfd list[8];
    for (unsigned i = 0; i < 8; ++i) {
        signals[i] = lkl_sys_eventfd2(0, LKL_O_NONBLOCK);
        assert(signals[i] >= 0);
        list[i] = (struct lkl_pollfd){signals[i], LKL_POLLIN, 0};
    }
    const long identity = lkl_sys_getuid();
    pthread_mutex_lock(&gate);
    ++arrived;
    pthread_cond_broadcast(&cv);
    while (!released) pthread_cond_wait(&cv, &gate);
    pthread_mutex_unlock(&gate);
    for (unsigned phase = 0; phase < 2; ++phase) {
        if (phase) {
            pthread_mutex_lock(&gate);
            ++warmed;
            pthread_cond_broadcast(&cv);
            while (warmed != clients) pthread_cond_wait(&cv, &gate);
            pthread_mutex_unlock(&gate);
        }
        *w = (Worker){0};
        sem_ups = sem_downs = sem_ns = 0;
        const uint64_t cpu = thread_time(), start = ticks();
        do {
            // Fixed UID in this immutable synthetic generation. File readiness
            // and pipe byte counts are always queried, never cached.
            if (cached) {
                assert(!MEASURE(POLL, lkl_sys_poll(list, 8, 0)));
            } else for (unsigned i = 0; i < 8; ++i) {
                assert(MEASURE(IDENTITY, lkl_sys_getuid()) == identity);
                assert(!MEASURE(POLL, lkl_sys_poll(list + i, 1, 0)));
            }
            int value = -1;
            assert(!MEASURE(PIPE_IOCTL, lkl_sys_ioctl(fds[0], FIONREAD_LINUX, (unsigned long)&value)) && !value);
            ++w->steps;
        } while (ticks() - start < (phase ? duration_ns : warm_ns));
        w->elapsed = ticks() - start;
        w->cpu = thread_time() - cpu;
        w->ups = sem_ups;
        w->downs = sem_downs;
        w->blocked = sem_ns;
    }
    for (unsigned i = 0; i < 8; ++i) assert(!lkl_sys_close(signals[i]));
    assert(!lkl_sys_close(fds[0]) && !lkl_sys_close(fds[1]));
    return NULL;
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    clients = (unsigned)strtoul(argv[1], NULL, 10);
    cached = (unsigned)strtoul(argv[2], NULL, 10);
    warm_ns = strtoul(argv[3], NULL, 10) * UINT64_C(1000000);
    duration_ns = strtoul(argv[4], NULL, 10) * UINT64_C(1000000);
    assert(clients && cached < 2 && duration_ns);
    int status = kernel_up();
    if (status) { fprintf(stderr, "kernel status=%d\n", status); return 1; }
    isolation();
    virtual_window();
    pthread_t *threads = calloc(clients, sizeof(*threads));
    Worker *data = calloc(clients, sizeof(*data));
    assert(threads && data);
    for (unsigned i = 0; i < clients; ++i) assert(!pthread_create(threads+i, NULL, bench, data+i));
    pthread_mutex_lock(&gate);
    while (arrived < clients) pthread_cond_wait(&cv, &gate);
    released = true;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&gate);
    for (unsigned i = 0; i < clients; ++i) {
        assert(!pthread_join(threads[i], NULL));
        Worker *w = &data[i];
        assert(w->steps && w->classes[POLL].count == w->steps * (cached ? 1 : 8));
        printf("LKL workers=%u grouped=%u worker=%u steps=%llu elapsed_ns=%llu sem_down=%llu sem_up=%llu "
               "sem_down_ns=%llu thread_cpu_ns=%llu", clients, cached, i, w->steps, w->elapsed,
               w->downs, w->ups, w->blocked, w->cpu);
        const char *names[] = {"uid", "poll", "ioctl"};
        for (unsigned j = 0; j < CLASSES; ++j) {
            const Timer *t = &w->classes[j];
            printf(" %s_calls=%llu %s_enter_ns=%llu %s_inside_ns=%llu %s_peak_ns=%llu",
                   names[j], t->count, names[j], t->wait, names[j], t->residence, names[j], t->peak);
        }
        puts("");
    }
    free(data);
    free(threads);
    kernel_down();
    puts("PASS isolated LKL");
}
